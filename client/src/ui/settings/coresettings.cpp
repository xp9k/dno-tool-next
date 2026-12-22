#include "ui/settings/coresettings.h"

#include "core/coreconnection.h"
#include "ui/common/coredata.h"
#include "ui/common/credentialselector.h"
#include "ui/common/hintlabel.h"
#include "ui/hosts/sshkeysdialog.h"
#include "ui/hosts/deviceeditdialog.h"
#include "ui/settings/configwidgets.h"
#include "ui/settings/recoverytab.h"
#include "ui/settings/storagetabs.h"
#include "ui/settings/tlskeybox.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QFont>
#include <QFormLayout>
#include <QFrame>
#include <QGridLayout>
#include <QGroupBox>
#include <QLabel>
#include <QMessageBox>
#include <QPointer>
#include <QPushButton>
#include <QSpinBox>
#include <QTabBar>
#include <QTabWidget>
#include <QVBoxLayout>

#include <algorithm>
#include <functional>
#include <memory>

namespace dno {

namespace {

// Строка поля с хинтом (всплывающей подсказкой): что параметр значит и на что влияет. Хинт показывается и над
// полем, и над его названием; длинный текст переносится по словам, иначе подсказка вытянулась бы в одну строку.
QString wrappedHint(const QString &text, int width = 64)
{
    QString out;
    int lineLength = 0;
    for (const QString &word : text.split(QLatin1Char(' '), Qt::SkipEmptyParts)) {
        if (lineLength > 0 && lineLength + 1 + word.size() > width) {
            out += QLatin1Char('\n');
            lineLength = 0;
        } else if (lineLength > 0) {
            out += QLatin1Char(' ');
            ++lineLength;
        }
        out += word;
        lineLength += word.size();
    }
    return out;
}

void addHinted(QFormLayout *form, const QString &label, QWidget *field, const QString &hint)
{
    form->addRow(label, field);
    const QString tip = wrappedHint(hint);
    field->setToolTip(tip);
    if (QWidget *name = form->labelForField(field))
        name->setToolTip(tip);
}

QWidget *formPage(QFormLayout *&form)
{
    auto *page = new QWidget;
    auto *outer = new QVBoxLayout(page);
    form = new QFormLayout;
    outer->addLayout(form);
    outer->addStretch(1);
    return page;
}

QLabel *note(const QString &text)
{
    return new HintLabel(text);
}

// Уровни журнала ядра: значение раздела log и подпись в окне.
QComboBox *newLogLevelCombo()
{
    auto *combo = new QComboBox;
    combo->addItem(QStringLiteral("Подробно (DEBUG)"), QStringLiteral("DEBUG"));
    combo->addItem(QStringLiteral("Обычный (INFO)"), QStringLiteral("INFO"));
    combo->addItem(QStringLiteral("Предупреждения (WARNING)"), QStringLiteral("WARNING"));
    combo->addItem(QStringLiteral("Только ошибки (ERROR)"), QStringLiteral("ERROR"));
    return combo;
}

void selectLevel(QComboBox *combo, const QString &value, const QString &fallback)
{
    int index = combo->findData(value.toUpper());
    if (index < 0)
        index = combo->findData(fallback);
    combo->setCurrentIndex(index);
}

} // namespace

CoreSettingsDialog::CoreSettingsDialog(CoreData *data, QWidget *parent) : QDialog(parent), m_data(data)
{
    setSizeGripEnabled(true);
    setWindowTitle(QStringLiteral("Настройки ядра"));
    resize(700, 620);
    auto *mainLayout = new QVBoxLayout(this);
    m_banner = new QFrame;
    m_banner->setObjectName(QStringLiteral("coreBanner"));
    auto *bannerLayout = new QVBoxLayout(m_banner);
    bannerLayout->setContentsMargins(12, 8, 12, 8);
    bannerLayout->setSpacing(2);
    m_bannerTitle = new QLabel;
    QFont titleFont = m_bannerTitle->font();
    titleFont.setBold(true);
    m_bannerTitle->setFont(titleFont);
    m_bannerDetail = new QLabel;
    m_bannerDetail->setWordWrap(true);
    bannerLayout->addWidget(m_bannerTitle);
    bannerLayout->addWidget(m_bannerDetail);
    mainLayout->addWidget(m_banner);
    m_tabs = new QTabWidget;
    mainLayout->addWidget(m_tabs);
    const QJsonObject settings = data->settings();

    // Служба и хранение: действия выполняются сразу, кнопками вкладок.
    m_daemonTab = new DaemonTab(data->connection());
    m_tabs->addTab(m_daemonTab, QStringLiteral("Состояние"));
    connect(m_daemonTab, &DaemonTab::openKeys, this, [this] { m_tabs->setCurrentIndex(PageKeys); });
    m_storageTab = new StorageTab(data->connection());
    m_tabs->addTab(m_storageTab, QStringLiteral("Хранение данных"));
    m_tabs->addTab(buildSshPage(settings.value(QStringLiteral("ssh")).toObject()), QStringLiteral("SSH"));
    m_keys = new SshKeysWidget(data->connection());
    m_keys->setExtendedActions(true);
    auto *keysPage = new QWidget;
    auto *keysLayout = new QVBoxLayout(keysPage);
    keysLayout->addWidget(m_keys);
    m_tabs->addTab(keysPage, QStringLiteral("Ключи SSH"));
    auto *tlsPage = new QWidget;
    auto *tlsLayout = new QVBoxLayout(tlsPage);
    tlsLayout->addWidget(new TlsKeyBox(data->connection()));
    tlsLayout->addStretch(1);
    m_tabs->addTab(tlsPage, QStringLiteral("Ключ TLS"));
    m_tabs->addTab(buildResourcesPage(settings.value(QStringLiteral("network")).toObject(),
                                      settings.value(QStringLiteral("execution")).toObject(),
                                      settings.value(QStringLiteral("log")).toObject()),
                   QStringLiteral("Сеть и ресурсы"));
    m_tabs->addTab(buildServersPage(), QStringLiteral("Серверы и интеграции"));
    m_tabs->addTab(new RecoveryTab(data->connection()), QStringLiteral("Recovery"));
    // Все вкладки видны без прокрутки и при крупном шрифте.
    m_tabs->tabBar()->ensurePolished();
    const QMargins margins = mainLayout->contentsMargins();
    resize(std::max(820, m_tabs->tabBar()->sizeHint().width() + margins.left() + margins.right() + 8), height());

    auto *buttons = new QDialogButtonBox;
    m_saveButton = buttons->addButton(QStringLiteral("Сохранить"), QDialogButtonBox::AcceptRole);
    buttons->addButton(QStringLiteral("Отмена"), QDialogButtonBox::RejectRole);
    m_saveButton->setToolTip(QStringLiteral("Сохраняет поля вкладок «SSH» и «Сеть и ресурсы». Кнопки вкладок «Состояние»,\n"
                                            "«Хранение данных», «Ключ TLS» и «Recovery» действуют сразу."));
    // Окно могли открыть до подключения к ядру: настройки и ресурсы подтягиваются, когда связь появилась, а
    // «Сохранить» недоступна, пока настоящих значений нет (иначе записались бы значения по умолчанию).
    m_settingsApplied = data->loaded();
    connect(m_credential->combo(), &QComboBox::activated, this, [this] { m_credentialEdited = true; });
    const auto settingsArrived = [this] {
        if (!m_settingsApplied && m_data->loaded()) {
            m_settingsApplied = true;
            applySettings();
        } else if (!m_credentialEdited) {
            m_credential->setCurrentIid(m_data->defaultCredentialIid());
        }
        updateSaveEnabled();
    };
    connect(data, &CoreData::settingsChanged, this, settingsArrived);
    connect(data, &CoreData::credentialsChanged, this, settingsArrived);
    connect(data->connection(), &CoreConnection::stateChanged, this, [this] {
        updateBanner();
        if (m_data->connection()->isConnected() && !resourcesLoaded())
            loadResources();
        updateSaveEnabled();
    });
    updateBanner();
    updateSaveEnabled();
    connect(buttons, &QDialogButtonBox::accepted, this, &CoreSettingsDialog::save);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    mainLayout->addWidget(buttons);
    loadResources();
}

QWidget *CoreSettingsDialog::buildSshPage(const QJsonObject &ssh)
{
    QFormLayout *form = nullptr;
    QWidget *page = formPage(form);
    m_port = new QSpinBox;
    m_port->setRange(1, 65535);
    m_port->setValue(ssh.value(QStringLiteral("port")).toInt(22));
    m_strict = new QCheckBox;
    m_strict->setChecked(ssh.value(QStringLiteral("strict_host_checking")).toBool());
    m_commandTimeout = new QSpinBox;
    m_commandTimeout->setRange(5, 300);
    m_commandTimeout->setValue(ssh.value(QStringLiteral("command_timeout")).toInt(30));
    m_commandTimeout->setSuffix(QStringLiteral(" сек"));
    m_connectTimeout = new QSpinBox;
    m_connectTimeout->setRange(1, 60);
    m_connectTimeout->setValue(ssh.value(QStringLiteral("connect_timeout")).toInt(5));
    m_connectTimeout->setSuffix(QStringLiteral(" сек"));
    m_credential = new CredentialSelector(m_data, true, QStringLiteral("(не выбраны)"));
    m_credential->setCurrentIid(m_data->defaultCredentialIid());
    m_credential->setToolTip(QStringLiteral("Учётные данные (логин/пароль) по умолчанию для всех хостов.\n"
                                            "Хосты со своими учётными данными перекрывают это значение.\n\n"
                                            "Кнопка справа открывает окно управления учётными данными."));
    m_locale = new QComboBox;
    m_locale->setEditable(true);
    m_locale->addItems(DeviceEditDialog::standardLocales());
    const QString locale = ssh.value(QStringLiteral("locale")).toString().trimmed();
    if (!locale.isEmpty()) {
        int index = m_locale->findText(locale);
        if (index < 0) {
            m_locale->insertItem(0, locale);
            index = 0;
        }
        m_locale->setCurrentIndex(index);
    } else {
        m_locale->setEditText(QString());
    }
    m_locale->setPlaceholderText(QStringLiteral("ru_RU.UTF-8"));
    m_locale->setToolTip(QStringLiteral(
        "Локаль, экспортируемая перед выполнением SSH-команд\n"
        "(LANG/LC_ALL/LC_CTYPE) для корректного вывода кириллицы.\n\n"
        "По умолчанию «ru_RU.UTF-8» (ROSA Linux).\n\n"
        "Оставьте поле пустым, если на хостах локаль ru_RU.UTF-8\n"
        "не сгенерирована (нет в `locale -a`) - это устранит\n"
        "предупреждение:\n"
        "  bash: warning: setlocale: LC_ALL: cannot change locale (ru_RU.UTF-8)\n\n"
        "Перекрывается per-device в свойствах устройства."));
    addHinted(form, QStringLiteral("Данные для входа по умолчанию:"), m_credential,
              QStringLiteral("Учётные данные (логин и пароль) по умолчанию для всех хостов. Хосты со своими учётными "
                             "данными перекрывают это значение. Кнопка справа открывает окно управления "
                             "учётными данными."));
    addHinted(form, QStringLiteral("Порт:"), m_port,
              QStringLiteral("Порт SSH по умолчанию. Для отдельного хоста его можно задать в свойствах хоста."));
    addHinted(form, QStringLiteral("Строгая проверка ключей:"), m_strict,
              QStringLiteral("Подключаться только к хостам, чей ключ уже есть в known_hosts. Выключено: ключи "
                             "неизвестных хостов принимаются без проверки."));
    addHinted(form, QStringLiteral("Таймаут команды:"), m_commandTimeout,
              QStringLiteral("Сколько ждать завершения одной команды на хосте; по истечении времени она прерывается."));
    addHinted(form, QStringLiteral("Таймаут подключения:"), m_connectTimeout,
              QStringLiteral("Сколько ждать установки SSH-соединения с хостом, прежде чем считать его недоступным."));
    addHinted(form, QStringLiteral("Локаль:"), m_locale,
              QStringLiteral("Локаль, экспортируемая перед выполнением SSH-команд (LANG, LC_ALL, LC_CTYPE) для "
                             "корректного вывода кириллицы. По умолчанию ru_RU.UTF-8 (ROSA Linux). Оставьте поле "
                             "пустым, если на хостах эта локаль не сгенерирована (нет в locale -a): это уберёт "
                             "предупреждение «bash: warning: setlocale: LC_ALL: cannot change locale». Перекрывается "
                             "в свойствах хоста."));
    return page;
}

QWidget *CoreSettingsDialog::buildResourcesPage(const QJsonObject &network, const QJsonObject &execution,
                                                const QJsonObject &log)
{
    auto *page = new QWidget;
    auto *outer = new QVBoxLayout(page);

    auto *ping = new QGroupBox(QStringLiteral("Проверка доступности"));
    auto *pingForm = new QFormLayout(ping);
    m_pingInterval = new QSpinBox;
    m_pingInterval->setRange(5, 300);
    m_pingInterval->setValue(network.value(QStringLiteral("ping_interval")).toInt(30));
    m_pingInterval->setSuffix(QStringLiteral(" сек"));
    m_pingTimeout = new QDoubleSpinBox;
    m_pingTimeout->setRange(0.5, 10.0);
    m_pingTimeout->setValue(network.value(QStringLiteral("ping_timeout")).toDouble(2.0));
    m_pingTimeout->setSingleStep(0.5);
    m_pingTimeout->setSuffix(QStringLiteral(" сек"));
    addHinted(pingForm, QStringLiteral("Интервал пинга:"), m_pingInterval,
              QStringLiteral("Как часто ядро проверяет доступность хостов. Меньше: статус обновляется быстрее, но "
                             "больше запросов в сети."));
    addHinted(pingForm, QStringLiteral("Таймаут пинга:"), m_pingTimeout,
              QStringLiteral("Сколько ждать ответа на пинг. Хост, не ответивший за это время, считается "
                             "недоступным; для медленных сетей значение лучше увеличить."));
    outer->addWidget(ping);

    auto *resources = new QGroupBox(QStringLiteral("Ресурсы: размеры пулов потоков"));
    m_resourcesBox = resources;
    auto *form = new QFormLayout(resources);
    m_threads = new ThreadCountSlider(network.value(QStringLiteral("thread_count")).toInt(8));
    m_commandThreads = new ThreadCountSlider(execution.value(QStringLiteral("thread_count")).toInt(8));
    m_thumbnailThreads = new ThreadCountSlider(8);
    m_webThreads = new ThreadCountSlider(4);
    m_cameraThreads = new ThreadCountSlider(8);
    m_cameraThreads->setMaxValue(32);  // предел настроек камер
    for (QWidget *widget : std::initializer_list<QWidget *>{m_thumbnailThreads, m_webThreads, m_cameraThreads})
        widget->setEnabled(false);  // значения придут от ядра
    addHinted(form, QStringLiteral("Потоки статусов и служебных операций:"), m_threads,
              QStringLiteral("Сколько проверок доступности хостов (пинг), сборов сведений о хосте и проверок "
                             "диагностики выполняется одновременно. Больше: быстрее обходится большой список, но выше "
                             "нагрузка на сеть и процессор. Лимит общий для программы, веб-интерфейса и нод."));
    addHinted(form, QStringLiteral("Потоки выполнения команд:"), m_commandThreads,
              QStringLiteral("Сколько задач и действий с хостами (команды по SSH, питание, блокировка) идёт "
                             "одновременно. Остальные ждут в очереди. Лимит общий для программы, веб-интерфейса и нод."));
    addHinted(form, QStringLiteral("Потоки миниатюр:"), m_thumbnailThreads,
              QStringLiteral("Сколько экранов хостов захватывается одновременно для миниатюр в списке. Влияет на "
                             "скорость обновления плиток и нагрузку на сеть, качество картинки не меняет."));
    addHinted(form, QStringLiteral("Потоки RFB-моста веб-интерфейса:"), m_webThreads,
              QStringLiteral("RFB - протокол удалённого экрана (VNC). Мост пересылает экран хоста в браузер, когда его "
                             "смотрят через веб-интерфейс: каждому открытому в браузере экрану нужен поток. Значение "
                             "ограничивает, сколько экранов можно смотреть через веб одновременно. Окна VNC самой "
                             "программы не затрагивает."));
    addHinted(form, QStringLiteral("Параллельные проверки камер:"), m_cameraThreads,
              QStringLiteral("Сколько камер ЕЦХД проверяется на доступность одновременно. Больше: быстрее "
                             "обновляется статус длинного списка камер, но выше нагрузка на сеть."));
    outer->addWidget(resources);
    outer->addWidget(note(QStringLiteral("Размеры пулов общие для программы, веб-интерфейса и нод и действуют на ядро: "
                                         "в системном режиме их задаёт администратор. Потоки сканера и карты сети "
                                         "выбираются в их окнах перед запуском.")));

    m_logBox = new QGroupBox(QStringLiteral("Журнал ядра"));
    auto *logForm = new QFormLayout(m_logBox);
    m_logLevel = newLogLevelCombo();
    m_journalLevel = newLogLevelCombo();
    m_repeatLimit = new QSpinBox;
    m_repeatLimit->setRange(0, 1000);
    m_repeatLimit->setSpecialValueText(QStringLiteral("без ограничения"));
    m_repeatLimit->setSuffix(QStringLiteral(" в минуту"));
    applyLogSettings(log);
    addHinted(logForm, QStringLiteral("Файл журнала:"), m_logLevel,
              QStringLiteral("Что пишется в файл logs/core.log каталога данных. Файл ограничен по размеру "
                             "(4 файла по 1 МБ), старые записи удаляются сами. «Подробно» - для поиска неполадок."));
    addHinted(logForm, QStringLiteral("Системный журнал:"), m_journalLevel,
              QStringLiteral("Что ядро выводит в stderr: у службы Linux это journald (journalctl -u dno-core). "
                             "По умолчанию только предупреждения и ошибки, чтобы журнал системы не заполнял диск."));
    addHinted(logForm, QStringLiteral("Одинаковых записей:"), m_repeatLimit,
              QStringLiteral("Сколько записей с одним текстом (например, «хост недоступен» для разных хостов) "
                             "выводится за минуту. Остальные пропускаются, в журнале остаётся их число."));
    outer->addWidget(m_logBox);
    outer->addStretch(1);
    return page;
}

void CoreSettingsDialog::applyLogSettings(const QJsonObject &log)
{
    selectLevel(m_logLevel, log.value(QStringLiteral("level")).toString(), QStringLiteral("INFO"));
    selectLevel(m_journalLevel, log.value(QStringLiteral("journal_level")).toString(), QStringLiteral("WARNING"));
    m_repeatLimit->setValue(log.value(QStringLiteral("repeat_limit")).toInt(10));
}

QWidget *CoreSettingsDialog::buildServersPage()
{
    auto *page = new QWidget;
    auto *outer = new QVBoxLayout(page);
    outer->addWidget(note(QStringLiteral("Серверы и внешние службы, с которыми работает ядро. Каждое окно сохраняет "
                                         "свои настройки само.")));
    auto *grid = new QGridLayout;
    struct Entry {
        const char *title;
        const char *text;
        void (CoreSettingsDialog::*signal)();
    };
    const Entry entries[] = {
        {"Veyon…", "Ключи, WebAPI, служба Veyon и диагностика", &CoreSettingsDialog::veyonRequested},
        {"VNC…", "Сервер, порт и пароль VNC", &CoreSettingsDialog::vncRequested},
        {"Миниатюры…", "Источник, интервал, размер, кэш", &CoreSettingsDialog::thumbnailsRequested},
        {"Веб-сервер…", "Адрес, HTTPS, LDAP, пользователи", &CoreSettingsDialog::webServerRequested},
        {"Ноды…", "Приём подключений, ключи, список нод", &CoreSettingsDialog::nodesRequested},
    };
    int row = 0;
    for (const Entry &entry : entries) {
        auto *button = new QPushButton(QString::fromUtf8(entry.title));
        connect(button, &QPushButton::clicked, this, entry.signal);
        grid->addWidget(button, row, 0);
        grid->addWidget(new QLabel(QString::fromUtf8(entry.text)), row, 1);
        ++row;
    }
    grid->setColumnStretch(1, 1);
    outer->addLayout(grid);
    outer->addStretch(1);
    return page;
}

void CoreSettingsDialog::updateSaveEnabled()
{
    const bool ready = m_settingsApplied && m_data->connection()->isConnected();
    m_saveButton->setEnabled(ready);
    m_saveButton->setToolTip(ready ? QStringLiteral("Сохраняет поля вкладок «SSH» и «Сеть и ресурсы». Кнопки вкладок "
                                                    "«Состояние», «Хранение данных», «Ключ TLS» и «Recovery» действуют сразу.")
                                   : QStringLiteral("Сохранение доступно после подключения к ядру: настройки ещё не получены."));
}

void CoreSettingsDialog::applySettings()
{
    const QJsonObject settings = m_data->settings();
    const QJsonObject ssh = settings.value(QStringLiteral("ssh")).toObject();
    const QJsonObject network = settings.value(QStringLiteral("network")).toObject();
    const QJsonObject execution = settings.value(QStringLiteral("execution")).toObject();
    m_port->setValue(ssh.value(QStringLiteral("port")).toInt(22));
    m_strict->setChecked(ssh.value(QStringLiteral("strict_host_checking")).toBool());
    m_commandTimeout->setValue(ssh.value(QStringLiteral("command_timeout")).toInt(30));
    m_connectTimeout->setValue(ssh.value(QStringLiteral("connect_timeout")).toInt(5));
    const QString locale = ssh.value(QStringLiteral("locale")).toString().trimmed();
    if (!locale.isEmpty()) {
        int index = m_locale->findText(locale);
        if (index < 0) {
            m_locale->insertItem(0, locale);
            index = 0;
        }
        m_locale->setCurrentIndex(index);
    } else {
        m_locale->setEditText(QString());
    }
    m_pingInterval->setValue(network.value(QStringLiteral("ping_interval")).toInt(30));
    m_pingTimeout->setValue(network.value(QStringLiteral("ping_timeout")).toDouble(2.0));
    m_threads->setValue(network.value(QStringLiteral("thread_count")).toInt(8));
    m_commandThreads->setValue(execution.value(QStringLiteral("thread_count")).toInt(8));
    applyLogSettings(settings.value(QStringLiteral("log")).toObject());
    m_credential->setCurrentIid(m_data->defaultCredentialIid());
}

void CoreSettingsDialog::updateBanner()
{
    const CoreConnection *connection = m_data->connection();
    const QString mode = connection->coreMode();
    const bool system = connection->coreStorage() == QLatin1String("system");
    QString title;
    QString detail;
    QString accent;
    if (!connection->isConnected()) {
        title = QStringLiteral("Нет связи с ядром");
        detail = QStringLiteral("Настройки недоступны, пока программа не подключится к ядру.");
        accent = QStringLiteral("#d9534f");
    } else {
        if (mode == QLatin1String("service"))
            title = QStringLiteral("Подключено к службе ядра");
        else if (mode == QLatin1String("owned"))
            title = QStringLiteral("Подключено к своему ядру программы");
        else
            title = QStringLiteral("Подключено к ядру, запущенному отдельно");
        title += system ? QStringLiteral(" · системные данные") : QStringLiteral(" · пользовательские данные");
        detail = system ? QStringLiteral("Настройки хранятся в каталоге системных данных и действуют для всех "
                                         "пользователей этого компьютера, в том числе для веб-сервера и нод.")
                        : QStringLiteral("Настройки хранятся в вашем профиле и действуют только для вашего ядра.");
        if (mode == QLatin1String("owned"))
            detail += QStringLiteral(" Ядро работает, пока открыта программа.");
        else if (mode == QLatin1String("service"))
            detail += QStringLiteral(" Ядро работает постоянно, пока служба запущена.");
        accent = system ? QStringLiteral("#d18c28") : QStringLiteral("#389d8c");
    }
    m_bannerTitle->setText(title);
    m_bannerDetail->setText(detail);
    m_banner->setStyleSheet(QStringLiteral("QFrame#coreBanner { background: palette(base); border: 1px solid %1; "
                                           "border-left: 6px solid %1; border-radius: 4px; }")
                                .arg(accent));
    const QString target = connection->targetText();
    setWindowTitle(QStringLiteral("Настройки ядра (%1)").arg(target));
    // Размеры пулов действуют на конкретное ядро: цель видна и у самой группы.
    if (m_resourcesBox)
        m_resourcesBox->setTitle(QStringLiteral("Ресурсы: размеры пулов потоков (%1)").arg(target));
}

void CoreSettingsDialog::loadResources()
{
    CoreConnection *connection = m_data->connection();
    connection->get(QStringLiteral("/thumbnails/settings"), this, [this](const ApiResult &result) {
        if (result.ok) {
            m_thumbnailThreadsInitial = result.object().value(QStringLiteral("settings")).toObject()
                                            .value(QStringLiteral("thread_count")).toInt(8);
            m_thumbnailThreads->setValue(m_thumbnailThreadsInitial);
            m_thumbnailThreads->setEnabled(true);
            m_thumbnailsLoaded = true;
        }
        resourceLoaded();
    });
    connection->get(QStringLiteral("/web"), this, [this](const ApiResult &result) {
        if (result.ok) {
            m_webThreadsInitial = result.object().value(QStringLiteral("settings")).toObject()
                                      .value(QStringLiteral("rfb_thread_count")).toInt(4);
            m_webThreads->setValue(m_webThreadsInitial);
            m_webThreads->setEnabled(true);
            m_webLoaded = true;
        }
        resourceLoaded();
    });
    connection->get(QStringLiteral("/cameras"), this, [this](const ApiResult &result) {
        if (result.ok) {
            m_cameraThreadsInitial = result.object().value(QStringLiteral("settings")).toObject()
                                         .value(QStringLiteral("ping_workers")).toInt(8);
            m_cameraThreads->setValue(m_cameraThreadsInitial);
            // Раздел камер с ошибкой чтения не перезаписывается: поле остаётся недоступным.
            const bool readable = result.object().value(QStringLiteral("load_error")).toString().isEmpty();
            m_cameraThreads->setEnabled(readable);
            m_camerasLoaded = readable;
        }
        resourceLoaded();
    });
}

void CoreSettingsDialog::resourceLoaded()
{
    applyMachineRights();
    if (resourcesLoaded())
        emit resourcesReady();
}

void CoreSettingsDialog::applyMachineRights()
{
    if (m_data->connection()->canManageMachine())
        return;
    for (QWidget *widget : std::initializer_list<QWidget *>{m_threads, m_commandThreads, m_thumbnailThreads,
                                                              m_webThreads, m_cameraThreads, m_logLevel,
                                                              m_journalLevel, m_repeatLimit})
        widget->setEnabled(false);
    m_resourcesBox->setTitle(QStringLiteral("Ресурсы: размеры пулов потоков (параметры службы, только просмотр)"));
    m_logBox->setTitle(QStringLiteral("Журнал ядра (параметры службы, только просмотр)"));
}

QJsonObject CoreSettingsDialog::settingsPatch() const
{
    // Только SSH, сеть, потоки заданий и журнал: остальное сохраняется своими запросами (см. save()).
    return QJsonObject{
        {QStringLiteral("ssh"),
         QJsonObject{{QStringLiteral("port"), m_port->value()},
                     {QStringLiteral("strict_host_checking"), m_strict->isChecked()},
                     {QStringLiteral("command_timeout"), m_commandTimeout->value()},
                     {QStringLiteral("connect_timeout"), m_connectTimeout->value()},
                     {QStringLiteral("locale"), m_locale->currentText().trimmed()}}},
        {QStringLiteral("network"),
         QJsonObject{{QStringLiteral("thread_count"), m_threads->value()},
                     {QStringLiteral("ping_interval"), m_pingInterval->value()},
                     {QStringLiteral("ping_timeout"), m_pingTimeout->value()}}},
        {QStringLiteral("execution"), QJsonObject{{QStringLiteral("thread_count"), m_commandThreads->value()}}},
        {QStringLiteral("log"),
         QJsonObject{{QStringLiteral("level"), m_logLevel->currentData().toString()},
                     {QStringLiteral("journal_level"), m_journalLevel->currentData().toString()},
                     {QStringLiteral("repeat_limit"), m_repeatLimit->value()}}},
    };
}

QString CoreSettingsDialog::selectedDefaultCredential() const
{
    return m_credential->currentIid();
}

void CoreSettingsDialog::save()
{
    // Запросы идут по одному: следующий после успеха предыдущего; первая ошибка останавливает сохранение.
    using Next = std::function<void(bool)>;
    using Step = std::function<void(const Next &)>;
    auto steps = std::make_shared<QList<Step>>();
    CoreConnection *connection = m_data->connection();

    steps->append([this, connection](const Next &next) {
        connection->request(QByteArrayLiteral("PATCH"), QStringLiteral("/settings"), settingsPatch(), {}, this,
                            [this, next](const ApiResult &result) {
                                if (!result.ok) {
                                    QMessageBox::warning(this, QStringLiteral("Настройки ядра"), result.message);
                                    next(false);
                                    return;
                                }
                                m_data->setSettings(result.object());
                                next(true);
                            });
    });
    const QString defaultCredential = selectedDefaultCredential();
    if (defaultCredential != m_data->defaultCredentialIid()) {
        steps->append([this, connection, defaultCredential](const Next &next) {
            // Пустая строка снимает учётные данные по умолчанию.
            connection->request(QByteArrayLiteral("PUT"), QStringLiteral("/credentials"),
                                QJsonObject{{QStringLiteral("default_iid"), defaultCredential}},
                                {{QStringLiteral("scope"), CoreData::HostsScope}}, this,
                                [this, next](const ApiResult &result) {
                                    if (result.ok)
                                        m_data->setCredentials(result.object());
                                    next(true);
                                });
        });
    }
    const auto resource = [&](bool loaded, int now, int before, const QByteArray &method, const QString &path,
                              const QJsonObject &body) {
        if (!loaded || now == before)
            return;
        steps->append([this, connection, method, path, body](const Next &next) {
            connection->request(method, path, body, {}, this, [this, next](const ApiResult &result) {
                if (!result.ok) {
                    QMessageBox::warning(this, QStringLiteral("Настройки ядра"), result.message);
                    next(false);
                    return;
                }
                next(true);
            });
        });
    };
    resource(m_thumbnailsLoaded, m_thumbnailThreads->value(), m_thumbnailThreadsInitial, QByteArrayLiteral("PUT"),
             QStringLiteral("/thumbnails/settings"),
             QJsonObject{{QStringLiteral("changes"),
                          QJsonObject{{QStringLiteral("thread_count"), m_thumbnailThreads->value()}}}});
    resource(m_webLoaded, m_webThreads->value(), m_webThreadsInitial, QByteArrayLiteral("PUT"),
             QStringLiteral("/web/settings"), QJsonObject{{QStringLiteral("rfb_thread_count"), m_webThreads->value()}});
    // Запись настроек камер заменяет раздел целиком: перед отправкой раздел читается заново (камеры могли
    // измениться в своём окне), меняется одно поле.
    if (m_camerasLoaded && m_cameraThreads->value() != m_cameraThreadsInitial) {
        const int workers = m_cameraThreads->value();
        steps->append([this, connection, workers](const Next &next) {
            connection->get(QStringLiteral("/cameras"), this, [this, connection, workers, next](const ApiResult &fresh) {
                if (!fresh.ok || !fresh.object().value(QStringLiteral("load_error")).toString().isEmpty()) {
                    QMessageBox::warning(this, QStringLiteral("Настройки ядра"),
                                         QStringLiteral("Не удалось прочитать настройки камер."));
                    next(false);
                    return;
                }
                QJsonObject cameras = fresh.object().value(QStringLiteral("settings")).toObject();
                cameras.insert(QStringLiteral("ping_workers"), workers);
                connection->request(QByteArrayLiteral("PUT"), QStringLiteral("/cameras/settings"),
                                    QJsonObject{{QStringLiteral("settings"), cameras}}, {}, this,
                                    [this, next](const ApiResult &result) {
                                        if (!result.ok)
                                            QMessageBox::warning(this, QStringLiteral("Настройки ядра"), result.message);
                                        next(result.ok);
                                    });
            });
        });
    }

    m_saveButton->setEnabled(false);
    auto run = std::make_shared<std::function<void(int)>>();
    QPointer<CoreSettingsDialog> self(this);
    *run = [self, steps, run](int index) {
        if (!self)
            return;
        if (index >= steps->size()) {
            self->finishSave();
            return;
        }
        (*steps)[index]([self, run, index](bool ok) {
            if (!self)
                return;
            if (!ok) {
                self->updateSaveEnabled();
                return;
            }
            (*run)(index + 1);
        });
    };
    (*run)(0);
}

void CoreSettingsDialog::finishSave()
{
    updateSaveEnabled();
    emit saved();
    accept();
}

} // namespace dno
