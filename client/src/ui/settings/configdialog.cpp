#include "ui/settings/configdialog.h"
#include "ui/common/clientsettings.h"

#include "ui/common/assets.h"
#include "ui/settings/configwidgets.h"
#include "ui/common/coredata.h"
#include "ui/common/icons.h"
#include "ui/common/theme.h"

#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QFile>
#include <QFormLayout>
#include <QGroupBox>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QMessageBox>
#include <QPushButton>
#include <QSpinBox>
#include <QTabWidget>
#include <QVBoxLayout>

namespace dno {

namespace {

QFormLayout *makeTab(QTabWidget *tabs, const QString &title)
{
    auto *page = new QWidget;
    auto *outer = new QVBoxLayout(page);
    auto *form = new QFormLayout;
    outer->addLayout(form);
    outer->addStretch(1);
    tabs->addTab(page, title);
    return form;
}

QStringList jsonStrings(const QJsonValue &value)
{
    QStringList out;
    for (const QJsonValue &item : value.toArray())
        out.append(item.toString());
    return out;
}

} // namespace

ConfigDialog::ConfigDialog(CoreData *data, QWidget *parent) : QDialog(parent), m_data(data), m_initial(data->settings())
{
    setSizeGripEnabled(true);
    setWindowTitle(QStringLiteral("Настройки"));
    auto *mainLayout = new QVBoxLayout(this);
    m_tabs = new QTabWidget;
    mainLayout->addWidget(m_tabs);
    setupDisplayTab(m_initial.value(QStringLiteral("display")).toObject());

    // «Внешний вид»: тема оформления и набор иконок.
    QFormLayout *appearance = makeTab(m_tabs, QStringLiteral("Внешний вид"));
    m_initialTheme = m_initial.value(QStringLiteral("theme")).toString(QLatin1String(FallbackThemeId));
    m_appliedTheme = m_initialTheme;
    m_theme = new QComboBox;
    for (const ThemeInfo &theme : listThemes()) {
        QString label = theme.name.isEmpty() ? theme.id : theme.name;
        if (theme.id != QLatin1String(SystemThemeId))
            label += theme.dark ? QStringLiteral(" (тёмная)") : QStringLiteral(" (светлая)");
        m_theme->addItem(label, theme.id);
    }
    m_theme->setCurrentIndex(qMax(0, m_theme->findData(m_initialTheme)));
    m_theme->setToolTip(QStringLiteral("Тема оформления интерфейса.\n"
                                       "«Системная» - нативный вид Windows/Linux.\n"
                                       "Остальные - палитра поверх стиля Fusion: цвета окон,\n"
                                       "меню, тултипов и элементов едины на всех системах.\n\n"
                                       "Применяется сразу, без перезапуска."));
    appearance->addRow(QStringLiteral("Тема:"), m_theme);
    m_initialIconTheme = m_initial.value(QStringLiteral("icon_theme")).toString(QStringLiteral("flat"));
    m_iconTheme = new QComboBox;
    QFile themesFile(assetPath(QStringLiteral("icons/themes.json")));
    if (themesFile.open(QIODevice::ReadOnly)) {
        for (const QJsonValue &value : QJsonDocument::fromJson(themesFile.readAll()).array()) {
            const QJsonObject theme = value.toObject();
            m_iconTheme->addItem(theme.value(QStringLiteral("name")).toString(), theme.value(QStringLiteral("id")).toString());
        }
    }
    m_iconTheme->setCurrentIndex(qMax(0, m_iconTheme->findData(m_initialIconTheme)));
    m_iconTheme->setToolTip(QStringLiteral("Набор иконок интерфейса.\n"
                                           "Flat - плоские, Classic - объёмные.\n\n"
                                           "Применяется сразу, без перезапуска."));
    appearance->addRow(QStringLiteral("Иконки:"), m_iconTheme);

    // Пачка переключений схлопывается в одно применение (дебаунс 200 мс).
    m_themeTimer.setSingleShot(true);
    m_themeTimer.setInterval(200);
    connect(&m_themeTimer, &QTimer::timeout, this, &ConfigDialog::applyPendingThemes);
    connect(m_theme, &QComboBox::currentIndexChanged, this, [this] {
        m_pendingTheme = m_theme->currentData().toString();
        m_themeTimer.start();
    });
    connect(m_iconTheme, &QComboBox::currentIndexChanged, this, [this] {
        m_pendingIconTheme = m_iconTheme->currentData().toString();
        m_themeTimer.start();
    });

    auto *buttons = new QDialogButtonBox;
    buttons->addButton(QStringLiteral("Сохранить"), QDialogButtonBox::AcceptRole);
    buttons->addButton(QStringLiteral("Отмена"), QDialogButtonBox::RejectRole);
    connect(buttons, &QDialogButtonBox::accepted, this, &ConfigDialog::save);
    connect(buttons, &QDialogButtonBox::rejected, this, &ConfigDialog::reject);
    mainLayout->addWidget(buttons);
}

void ConfigDialog::setupDisplayTab(const QJsonObject &display)
{
    auto *page = new QWidget;
    auto *outer = new QVBoxLayout(page);
    m_queryInfo = new QCheckBox(QStringLiteral("Запрашивать сведения при пинге"));
    m_queryInfo->setChecked(display.value(QStringLiteral("query_info_on_ping")).toBool());
    m_queryInfo->setToolTip(QStringLiteral("Каждый пинг, на который хост ответил, запускает сбор сведений\n"
                                           "по SSH: вошедший пользователь, имя компьютера, время работы,\n"
                                           "память и т. п. Сведения обновляются с интервалом пинга.\n"
                                           "Без галочки выполняются только пинги."));
    outer->addWidget(m_queryInfo);
    auto *dependents = new QVBoxLayout;
    dependents->setContentsMargins(22, 0, 0, 0);
    outer->addLayout(dependents);

    auto *tooltipGroup = new QGroupBox(QStringLiteral("Подсказка хоста"));
    auto *tooltipLayout = new QVBoxLayout(tooltipGroup);
    m_tooltipInfo = new QCheckBox(QStringLiteral("Информация о хосте"));
    m_tooltipInfo->setChecked(display.value(QStringLiteral("tooltip_info_on_ping")).toBool());
    m_tooltipInfo->setToolTip(QStringLiteral("Показывать собранные сведения в подсказке при наведении.\n"
                                             "Что показывать, выбирается кнопкой «Информация в тултипе хоста»\n"
                                             "на панели вида. Нужен запрос сведений при пинге."));
    tooltipLayout->addWidget(m_tooltipInfo);
    dependents->addWidget(tooltipGroup);

    auto *captionsGroup = new QGroupBox(QStringLiteral("Подписи хостов в списке"));
    auto *captionsLayout = new QVBoxLayout(captionsGroup);
    const QStringList current = jsonStrings(display.value(QStringLiteral("host_captions")));
    QStringList order = jsonStrings(display.value(QStringLiteral("host_caption_order")));
    if (order.isEmpty())
        order = {QStringLiteral("name"), QStringLiteral("host"), QStringLiteral("hostname"), QStringLiteral("user")};
    const QHash<QString, QString> labels{{QStringLiteral("name"), QStringLiteral("Имя")},
                                         {QStringLiteral("host"), QStringLiteral("IP-адрес")},
                                         {QStringLiteral("hostname"), QStringLiteral("Имя компьютера (hostname)")},
                                         {QStringLiteral("user"), QStringLiteral("Вошедший пользователь")}};
    QList<OrderedCheckList::Row> rows;
    for (const QString &key : order)
        rows.append({key, labels.value(key, key), current.contains(key)});
    m_captions = new OrderedCheckList;
    m_captions->setRows(rows, {{QStringLiteral("name"), QStringLiteral("Имя хоста из списка.")},
                               {QStringLiteral("host"), QStringLiteral("Адрес хоста (IP или имя в сети).")},
                               {QStringLiteral("hostname"), QStringLiteral("Имя компьютера на самом хосте (hostname).\n"
                                                                           "Нужен запрос сведений при пинге.")},
                               {QStringLiteral("user"), QStringLiteral("Пользователь, вошедший в систему на компьютере\n"
                                                                       "(локальный или графический сеанс, не вход по SSH).\n"
                                                                       "Нужен запрос сведений при пинге.")}});
    captionsLayout->addWidget(m_captions);
    m_userMode = new QComboBox;
    m_userMode->addItem(QStringLiteral("учётная запись"), QStringLiteral("login"));
    m_userMode->addItem(QStringLiteral("полное имя"), QStringLiteral("full"));
    m_userMode->addItem(QStringLiteral("оба"), QStringLiteral("both"));
    m_userMode->setCurrentIndex(qMax(0, m_userMode->findData(display.value(QStringLiteral("user_mode")).toString())));
    m_userMode->setToolTip(QStringLiteral("Учётная запись - логин (teacher).\n"
                                          "Полное имя - из сведений учётной записи на хосте (GECOS).\n"
                                          "Оба - «teacher (Иванова М. П.)».\n"
                                          "Если полное имя не задано, показывается логин."));
    m_captions->setRowWidget(QStringLiteral("user"), m_userMode);
    connect(m_captions, &OrderedCheckList::itemChanged, this, &ConfigDialog::syncQueryDependents);
    connect(m_queryInfo, &QCheckBox::toggled, this, &ConfigDialog::syncQueryDependents);
    syncQueryDependents();
    dependents->addWidget(captionsGroup);

    auto *viewForm = new QFormLayout;
    m_expand = new QCheckBox;
    m_expand->setChecked(m_initial.value(QStringLiteral("expand")).toBool());
    m_kaomoji = new QCheckBox;
    m_kaomoji->setChecked(m_initial.value(QStringLiteral("kaomoji_enabled")).toBool(true));
    m_kaomoji->setToolTip(QStringLiteral("Показывать каомодзи-эмоции в статусной строке\n"
                                         "(меняются в зависимости от результата операции)"));
    m_groupOrder = new QComboBox;
    m_groupOrder->addItem(QStringLiteral("по добавлению"), QStringLiteral("added"));
    m_groupOrder->addItem(QStringLiteral("по алфавиту"), QStringLiteral("name"));
    m_groupOrder->setCurrentIndex(qMax(0, m_groupOrder->findData(display.value(QStringLiteral("group_order")).toString())));
    m_groupOrder->setToolTip(QStringLiteral("Порядок групп отмеченных хостов в списке.\n"
                                            "По добавлению - новая группа встаёт в конец.\n"
                                            "По алфавиту - по имени папки, хосты без папки в конце."));
    viewForm->addRow(QStringLiteral("Порядок групп в списке:"), m_groupOrder);
    viewForm->addRow(QStringLiteral("Разворачивать деревья:"), m_expand);
    viewForm->addRow(QStringLiteral("Каомодзи в статус-строке:"), m_kaomoji);
    outer->addLayout(viewForm);
    outer->addStretch(1);
    m_tabs->addTab(page, QStringLiteral("Отображение"));
}

void ConfigDialog::syncQueryDependents()
{
    // От запроса сведений зависят «Информация о хосте» и поля подписи из сведений.
    const bool enabled = m_queryInfo->isChecked();
    m_tooltipInfo->setEnabled(enabled);
    const QSignalBlocker blocker(m_captions);
    m_captions->setCheckable(QStringLiteral("hostname"), enabled);
    m_captions->setCheckable(QStringLiteral("user"), enabled);
    m_userMode->setEnabled(enabled && m_captions->isChecked(QStringLiteral("user")));
}

void ConfigDialog::applyPendingThemes()
{
    bool changed = false;
    if (!m_pendingTheme.isEmpty()) {
        m_appliedTheme = applyTheme(*qApp, m_pendingTheme);
        m_pendingTheme.clear();
        changed = true;
    }
    if (!m_pendingIconTheme.isEmpty()) {
        icons::setTheme(m_pendingIconTheme);
        m_pendingIconTheme.clear();
        changed = true;
    }
    if (changed)
        emit appearanceChanged();
}

QVariantMap ConfigDialog::clientValues() const
{
    // Параметры, нужные только приложению: хранятся у пользователя (config.conf, [ui.settings]), ядру не уходят.
    return QVariantMap{
        {QStringLiteral("theme"), m_appliedTheme},
        {QStringLiteral("icon_theme"), icons::theme()},
        {QStringLiteral("kaomoji_enabled"), m_kaomoji->isChecked()},
        {QStringLiteral("expand"), m_expand->isChecked()},
        {QStringLiteral("host_captions"), m_captions->checked()},
        {QStringLiteral("host_caption_order"), m_captions->order()},
        {QStringLiteral("user_mode"), m_userMode->currentData().toString()},
        {QStringLiteral("group_order"), m_groupOrder->currentData().toString()},
        {QStringLiteral("tooltip_info_on_ping"), m_tooltipInfo->isChecked()},
        {QStringLiteral("query_info_on_ping"), m_queryInfo->isChecked()},
    };
}

void ConfigDialog::save()
{
    // Выбор, который дебаунс ещё не применил, применяется сейчас: сохраняется фактический id.
    m_themeTimer.stop();
    m_pendingTheme = m_theme->currentData().toString();
    m_pendingIconTheme = m_iconTheme->currentData().toString();
    applyPendingThemes();
    // Всё в этом окне нужно только приложению и хранится у пользователя; ядру уходит подписка главного окна
    // (сведения о хостах при пинге), её отправляет MainWindow по изменению настроек.
    ClientSettings().setValues(clientValues());
    m_data->applyClientSettings();
    m_initialTheme = m_appliedTheme;
    m_initialIconTheme = icons::theme();
    emit saved();
    QDialog::accept();
}

void ConfigDialog::reject()
{
    // Отмена: вернуть темы, которые были до открытия окна (только если менялись).
    m_themeTimer.stop();
    m_pendingTheme.clear();
    m_pendingIconTheme.clear();
    bool changed = false;
    if (m_appliedTheme != m_initialTheme) {
        m_appliedTheme = applyTheme(*qApp, m_initialTheme);
        changed = true;
    }
    if (icons::theme() != m_initialIconTheme) {
        icons::setTheme(m_initialIconTheme);
        changed = true;
    }
    if (changed)
        emit appearanceChanged();
    QDialog::reject();
}

} // namespace dno
