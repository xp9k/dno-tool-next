#include "ui/tools/partitioneditor.h"

#include "core/coreconnection.h"
#include "protocol/configfile.h"
#include "protocol/recovery.h"
#include "ui/vnc/vncviewer.h"
#include "ui/common/hintlabel.h"
#include "ui/common/icons.h"
#include "ui/common/recoverystate.h"
#include "ui/common/viewstate.h"
#include "ui/main/devicetree.h"
#include "ui/main/toolbars.h"
#include "ui/tools/clonemodel.h"
#include "ui/tools/clonewizard.h"
#include "ui/tools/efiboot.h"
#include "ui/tools/restoreimage.h"

#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QCloseEvent>
#include <QComboBox>
#include <QDateTime>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QDialogButtonBox>
#include <QFontDatabase>
#include <QFormLayout>
#include <QFrame>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QJsonDocument>
#include <QKeySequence>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QScrollArea>
#include <QSettings>
#include <QSpinBox>
#include <QSplitter>
#include <QTabWidget>
#include <QTime>
#include <QTimer>
#include <QToolBar>
#include <QToolButton>
#include <QTreeWidget>
#include <QUuid>
#include <QVBoxLayout>

#include <algorithm>

namespace dno {

namespace {

QString str(const QJsonObject &object, const char *key)
{
    return object.value(QLatin1String(key)).toString();
}

qint64 num(const QJsonObject &object, const char *key)
{
    return qint64(object.value(QLatin1String(key)).toDouble());
}

QString sizeText(qint64 value)
{
    constexpr double gib = 1024.0 * 1024.0 * 1024.0;
    if (value < 0)
        return QStringLiteral("?");
    if (value == 0)
        return QStringLiteral("0 Б");
    if (value >= qint64(gib))
        return QStringLiteral("%1 ГиБ").arg(QString::number(value / gib, 'f', 1).replace(QLatin1Char('.'), QLatin1Char(',')));
    if (value >= PartitionEditorDialog::Mib)
        return QStringLiteral("%1 МиБ").arg(value / PartitionEditorDialog::Mib);
    return QStringLiteral("%1 КиБ").arg(std::max<qint64>(1, value / 1024));
}

QString fsTitle(const QString &fstype)
{
    return fstype.isEmpty() ? QStringLiteral("без ФС") : fstype;
}

void collectNames(const QJsonArray &nodes, QHash<QString, QString> &names)
{
    for (const QJsonValue &value : nodes) {
        const QJsonObject node = value.toObject();
        if (str(node, "kind") == QLatin1String("host")) {
            const QJsonObject host = node.value(QStringLiteral("host")).toObject();
            const QString name = str(host, "name");
            names.insert(str(host, "iid"), name.isEmpty() ? str(host, "host") : name);
        } else {
            collectNames(node.value(QStringLiteral("children")).toArray(), names);
        }
    }
}

const QString windowTitleText = QStringLiteral("Редактор разделов");

// Окно размера и места раздела: свободно перед, размер, свободно после (МиБ); для нового раздела -
// ещё ФС, метка, имя и тип.
class PartitionSizeDialog : public QDialog
{
public:
    struct Range {
        qint64 low = 0;       // начало доступного места
        qint64 high = 0;      // конец доступного места
        qint64 start = 0;     // начало раздела сейчас
        qint64 size = 0;      // размер сейчас
        qint64 minSize = Mib;
        qint64 maxSize = 0;
        bool move = true;
        QString fstype;
        qint64 usedBytes = -1;
        bool created = false;
    };
    static constexpr qint64 Mib = PartitionEditorDialog::Mib;

    PartitionSizeDialog(const QString &title, const Range &range, QWidget *parent) : QDialog(parent), m_range(range)
    {
        setWindowTitle(title);
        auto *layout = new QVBoxLayout(this);
        // Полоса места: края раздела тянутся мышью, середина передвигает раздел.
        m_bar = new PartitionRangeWidget;
        m_bar->setPartition(range.fstype, range.usedBytes, range.created);
        if (!range.created) {
            m_usage = new QLabel;
            m_usage->setObjectName(QStringLiteral("partitionUsage"));
            m_usage->setTextFormat(Qt::PlainText);
            m_usage->setAlignment(Qt::AlignCenter);
            layout->addWidget(m_usage);
        }
        layout->addWidget(m_bar);
        m_form = new QFormLayout;
        layout->addLayout(m_form);
        const auto spin = [](qint64 max) {
            auto *box = new QSpinBox;
            box->setRange(0, int(std::min<qint64>(max, 2147483647)));
            box->setSuffix(QStringLiteral(" МиБ"));
            box->setAccelerated(true);
            return box;
        };
        const qint64 total = (range.high - range.low) / Mib;
        m_before = spin(total);
        m_size = spin(total);
        m_after = spin(total);
        m_initBefore = (range.start - range.low) / Mib;
        m_initSize = range.size / Mib;
        m_size->setMinimum(int(std::max<qint64>(1, (range.minSize + Mib - 1) / Mib)));
        m_size->setMaximum(int(std::max<qint64>(m_size->minimum(), range.maxSize / Mib)));
        m_before->setValue(int(m_initBefore));
        m_size->setValue(int(m_initSize));
        m_before->setEnabled(range.move);
        m_bar->setLimits(total, m_size->minimum(), m_size->maximum(), range.move);
        syncAfter();
        connect(m_bar, &PartitionRangeWidget::rangeChanged, this, [this](qint64 before, qint64 size) {
            if (m_sync)
                return;
            m_sync = true;
            m_before->setValue(int(before));
            m_size->setValue(int(size));
            syncAfter();
            m_sync = false;
        });
        m_form->addRow(QStringLiteral("Свободно перед:"), m_before);
        m_form->addRow(QStringLiteral("Размер:"), m_size);
        m_form->addRow(QStringLiteral("Свободно после:"), m_after);
        m_limits = new HintLabel(QStringLiteral("Наименьший размер %1, наибольший %2, место %3%4")
                                     .arg(sizeText(qint64(m_size->minimum()) * Mib), sizeText(qint64(m_size->maximum()) * Mib),
                                          sizeText(range.high - range.low),
                                          range.move ? QString() : QStringLiteral(" (раздел не перемещается)")));
        m_form->addRow(QString(), m_limits);
        connect(m_before, &QSpinBox::valueChanged, this, [this] {
            if (m_sync)
                return;
            m_sync = true;
            const int room = int((m_range.high - m_range.low) / Mib) - m_before->value();
            if (m_size->value() > room)
                m_size->setValue(std::max(m_size->minimum(), room));
            if (m_before->value() + m_size->value() > (m_range.high - m_range.low) / Mib)
                m_before->setValue(int((m_range.high - m_range.low) / Mib) - m_size->value());
            syncAfter();
            m_sync = false;
        });
        connect(m_size, &QSpinBox::valueChanged, this, [this] {
            if (m_sync)
                return;
            m_sync = true;
            const int total = int((m_range.high - m_range.low) / Mib);
            if (m_before->value() + m_size->value() > total)
                m_before->setValue(std::max(0, total - m_size->value()));
            syncAfter();
            m_sync = false;
        });
        connect(m_after, &QSpinBox::valueChanged, this, [this] {
            if (m_sync)
                return;
            m_sync = true;
            const int total = int((m_range.high - m_range.low) / Mib);
            const int size = std::clamp(total - m_before->value() - m_after->value(), m_size->minimum(), m_size->maximum());
            m_size->setValue(size);
            syncAfter();
            m_sync = false;
        });
        m_extra = new QFormLayout;
        layout->addLayout(m_extra);
        auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
        layout->addWidget(buttons);
        connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
        connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    }

    QFormLayout *extra() const { return m_extra; }
    QSpinBox *sizeBox() const { return m_size; }
    QSpinBox *beforeBox() const { return m_before; }

    // Начало и размер в байтах: неизменённые поля сохраняют точные прежние значения.
    qint64 start() const
    {
        return m_before->value() == m_initBefore ? m_range.start : m_range.low + qint64(m_before->value()) * Mib;
    }
    qint64 size() const
    {
        const qint64 total = (m_range.high - m_range.low) / Mib;
        if (m_size->value() == m_initSize && m_before->value() == m_initBefore)
            return m_range.size;
        // Раздел до конца места: конец - точная граница места.
        if (m_before->value() + m_size->value() == total)
            return m_range.high - start();
        return qint64(m_size->value()) * Mib;
    }

private:
    void syncAfter()
    {
        const bool was = m_after->blockSignals(true);
        m_after->setValue(int(std::max<qint64>(0, (m_range.high - m_range.low) / Mib - m_before->value() - m_size->value())));
        m_after->blockSignals(was);
        m_bar->setRange(m_before->value(), m_size->value(), size());
        if (m_usage)
            m_usage->setText(m_bar->usageText());
    }

    Range m_range;
    PartitionRangeWidget *m_bar = nullptr;
    QLabel *m_usage = nullptr;
    QFormLayout *m_form = nullptr;
    QFormLayout *m_extra = nullptr;
    QSpinBox *m_before = nullptr;
    QSpinBox *m_size = nullptr;
    QSpinBox *m_after = nullptr;
    HintLabel *m_limits = nullptr;
    qint64 m_initBefore = 0;
    qint64 m_initSize = 0;
    bool m_sync = false;
};

QComboBox *fsCombo(const QJsonArray &formats, const QString &current)
{
    auto *combo = new QComboBox;
    for (const QJsonValue &value : formats) {
        const QString fs = value.toString();
        combo->addItem(fs.isEmpty() ? QStringLiteral("Без ФС (очистить)") : fs, fs);
    }
    const int index = combo->findData(current);
    combo->setCurrentIndex(index >= 0 ? index : 0);
    return combo;
}

QComboBox *typeCombo(const QJsonArray &types, const QString &currentKey)
{
    auto *combo = new QComboBox;
    combo->addItem(QStringLiteral("По файловой системе"), QString());
    for (const QJsonValue &value : types) {
        const QJsonObject type = value.toObject();
        combo->addItem(str(type, "text"), str(type, "key"));
    }
    const int index = combo->findData(currentKey);
    combo->setCurrentIndex(index >= 0 ? index : 0);
    return combo;
}

} // namespace

PartitionEditorDialog::PartitionEditorDialog(CoreConnection *connection, const QJsonArray &tree, QWidget *parent,
                                             bool recoveryOnly)
    : QDialog(parent), m_connection(connection), m_recoveryOnly(recoveryOnly)
{
    setSizeGripEnabled(true);
    setWindowTitle(m_recoveryOnly ? QStringLiteral("Рекавери. Восстановление") : windowTitleText);
    // Папка хранилища образов ядра: туда по умолчанию открываются и сохраняются образы.
    m_connection->request("GET", QStringLiteral("/clone/images/store"), QJsonValue(),
                          {{QStringLiteral("items"), QStringLiteral("false")}}, this, [this](const ApiResult &result) {
                              if (result.ok)
                                  m_storeDir = QDir::toNativeSeparators(
                                      result.object().value(QStringLiteral("directory")).toString());
                          });
    setMinimumSize(820, 540);
    resize(1220, 780);
    collectNames(tree, m_names);

    auto *layout = new QVBoxLayout(this);
    auto *intro = new HintLabel(m_recoveryOnly ? QStringLiteral(
        "Отметьте хост. Если работает обычная система, её разметка читается по SSH: операции копятся в очереди, а "
        "«Выполнить в Recovery» перезагружает хост в DNO Recovery, он выполняет очередь сам и возвращается в систему. "
        "Для работы в Recovery вживую выберите «Перезагрузить в Recovery…»; если Recovery уже загружен, нажмите "
        "«Подключиться по IP». Recovery, загруженный на хосте вручную, сам подключается к ядру и восстанавливает "
        "образы или ставит систему с ISO хранилища со своей консоли.")
        : QStringLiteral(
        "Отметьте хост в дереве: его разметка читается по SSH. Операции копятся в очереди и сразу видны на полосах; "
        "на хосте они выполняются только по «Применить». Край раздела на полосе можно перетащить мышью. Подключение, "
        "отключение и восстановление из образа выполняются сразу."));
    intro->setWordWrap(true);
    layout->addWidget(intro);

    m_split = new QSplitter(Qt::Horizontal);
    auto *left = new QWidget;
    auto *leftLayout = new QVBoxLayout(left);
    leftLayout->setContentsMargins(0, 0, 0, 0);
    m_search = new QLineEdit;
    m_search->setPlaceholderText(QStringLiteral("Поиск хоста"));
    m_search->setClearButtonEnabled(true);
    m_hosts = new DeviceTreeView;
    m_hosts->setReadOnly(true);
    m_hosts->setSingleCheck(true);
    m_hosts->loadSnapshot(tree);
    leftLayout->addWidget(m_search);
    leftLayout->addWidget(m_hosts, 1);
    connect(m_search, &QLineEdit::textChanged, m_hosts, &DeviceTreeView::applyFilter);
    m_split->addWidget(left);
    m_split->addWidget(buildRight());
    m_split->setStretchFactor(0, 0);
    m_split->setStretchFactor(1, 1);
    m_split->setSizes({260, 960});
    layout->addWidget(m_split, 1);

    auto *bottom = new QHBoxLayout;
    m_status = new QLabel(QStringLiteral("Отметьте хост"));
    m_status->setWordWrap(true);
    m_status->setTextFormat(Qt::PlainText);
    m_status->setTextInteractionFlags(Qt::TextSelectableByMouse);
    bottom->addWidget(m_status, 1);
    m_closeRow = new QPushButton(QStringLiteral("Закрыть"));
    connect(static_cast<QPushButton *>(m_closeRow), &QPushButton::clicked, this, &PartitionEditorDialog::reject);
    bottom->addWidget(m_closeRow);
    layout->addLayout(bottom);

    m_hostTimer = new QTimer(this);
    m_hostTimer->setSingleShot(true);
    m_hostTimer->setInterval(300);
    connect(m_hostTimer, &QTimer::timeout, this, &PartitionEditorDialog::hostChanged);
    connect(m_hosts, &DeviceTreeView::checkedChanged, this, [this] {
        if (!m_syncing && m_hosts->singleCheckedIid() != m_iid)
            m_hostTimer->start();
    });

    m_settings = new QSettings(ViewState::fileName(), configfile::settingsFormat(), this);
    m_settings->beginGroup(QStringLiteral("partition_editor"));
    const QByteArray split = m_settings->value(QStringLiteral("splitter")).toByteArray();
    if (!split.isEmpty())
        m_split->restoreState(split);
    const QByteArray vsplit = m_settings->value(QStringLiteral("vsplitter")).toByteArray();
    if (!vsplit.isEmpty())
        m_vsplit->restoreState(vsplit);
    const QByteArray header = m_settings->value(QStringLiteral("header")).toByteArray();
    if (!header.isEmpty())
        m_table->header()->restoreState(header);
    m_syncing = true;
    m_mode->setCurrentIndex(std::max(0, m_mode->findData(m_settings->value(QStringLiteral("mode")).toString())));
    m_syncing = false;
    rebuild();
    // Хосты, которые уже в режиме обслуживания (окно открыто заново).
    m_connection->request("GET", QStringLiteral("/partitions/agents"), QJsonObject(), {}, this, [this](const ApiResult &result) {
        if (!result.ok)
            return;
        for (const QJsonValue &item : result.object().value(QStringLiteral("items")).toArray())
            applyAgent(item.toObject());
    });
}

QAction *PartitionEditorDialog::makeAction(Action id, const QString &text, const char *icon, const QString &tip)
{
    auto *action = new QAction(text, this);
    if (icon && *icon) {
        action->setIcon(icons::icon(QLatin1String(icon)));
        action->setProperty("dnoIconKey", QLatin1String(icon));
    }
    action->setToolTip(tip);
    action->setProperty("dnoBaseTip", tip);
    m_actions.insert(id, action);
    return action;
}

QWidget *PartitionEditorDialog::buildRight()
{
    auto *right = new QWidget;
    auto *layout = new QVBoxLayout(right);
    layout->setContentsMargins(0, 0, 0, 0);
    auto *head = new QHBoxLayout;
    m_title = new QLabel;
    QFont bold = m_title->font();
    bold.setBold(true);
    m_title->setFont(bold);
    head->addWidget(m_title);
    // «Обновить» - значок рядом с хостом: перечитывает разметку того, что подписано слева от него.
    QAction *refresh = makeAction(RefreshAction, QStringLiteral("Обновить"), "menu_refresh",
                                  QStringLiteral("Прочитать разметку хоста заново"));
    m_refreshButton = new QToolButton;
    m_refreshButton->setDefaultAction(refresh);
    m_refreshButton->setToolButtonStyle(Qt::ToolButtonIconOnly);
    m_refreshButton->setAutoRaise(true);
    m_refreshButton->setIconSize(QSize(16, 16));
    head->addWidget(m_refreshButton);
    head->addStretch(1);
    m_installerScreen = new QPushButton(QStringLiteral("Подключиться по VNC"));
    m_installerScreen->setObjectName(QStringLiteral("recoveryVnc"));
    m_installerScreen->setAutoDefault(false);
    m_installerScreen->setToolTip(QStringLiteral("Открыть экран установщика МОС через защищённый канал Recovery"));
    head->addWidget(m_installerScreen);
    connect(m_installerScreen, &QPushButton::clicked, this, &PartitionEditorDialog::openRecoveryScreen);
    m_progress = new QProgressBar;
    m_progress->setRange(0, 0);
    m_progress->setMaximumWidth(160);
    m_progress->setTextVisible(false);
    m_progress->hide();
    head->addWidget(m_progress);
    layout->addLayout(head);

    // Панель как у главного окна (значки 32x32, только значки: подписи - в подсказках).
    auto *toolbar = new BaseToolbar;
    m_toolbar = toolbar;
    // Кнопка-меню группы: пункты - действия, кнопка выключена, когда выключены все пункты.
    const auto group = [this](const QString &text, const char *icon, const QList<QAction *> &items) {
        auto *menu = new QMenu(this);
        for (QAction *item : items) {
            if (item)
                menu->addAction(item);
            else
                menu->addSeparator();
        }
        auto *button = new QAction(text, this);
        button->setIcon(icons::icon(QLatin1String(icon)));
        button->setProperty("dnoIconKey", QLatin1String(icon));
        button->setMenu(menu);
        m_toolbar->addAction(button);
        if (auto *tool = qobject_cast<QToolButton *>(m_toolbar->widgetForAction(button)))
            tool->setPopupMode(QToolButton::InstantPopup);
        QList<QAction *> members;
        for (QAction *item : items) {
            if (item)
                members.append(item);
        }
        m_groups.append({button, members});
        return menu;
    };
    m_toolbar->addAction(makeAction(CreateAction, QStringLiteral("Создать"), "menu_new_file",
                                    QStringLiteral("Новый раздел в выбранном свободном месте")));
    m_toolbar->addAction(makeAction(DeleteAction, QStringLiteral("Удалить"), "menu_delete",
                                    QStringLiteral("Удалить выбранный раздел")));
    group(QStringLiteral("Изменить"), "menu_edit_path",
          {makeAction(ResizeAction, QStringLiteral("Размер и место…"), "menu_edit_path",
                      QStringLiteral("Изменить размер раздела или переместить его")),
           makeAction(FormatAction, QStringLiteral("Форматировать…"), "info_disk",
                      QStringLiteral("Создать на разделе новую файловую систему")),
           makeAction(RestoreAction, QStringLiteral("Восстановить из образа…"), "snapshot_restore",
                      QStringLiteral("Развернуть раздел из образа .dnoimg (сохранённого клонированием) на выбранный "
                                     "раздел или в свободное место, а на выбранный диск - диск образа целиком, сразу")),
           makeAction(SaveImageAction, QStringLiteral("Сохранить в образ…"), "snapshot_create",
                      QStringLiteral("Сохранить выбранный раздел или диск целиком (все разделы и таблицу) в файл образа "
                                     ".dnoimg на этом компьютере (имя по хосту, разделу и времени); из образа он "
                                     "разворачивается «Восстановить из образа…» или мастером")),
           makeAction(CheckAction, QStringLiteral("Проверить ФС"), "scan_analyze",
                      QStringLiteral("Проверить и исправить файловую систему"))});
    group(QStringLiteral("Свойства"), "menu_info",
          {makeAction(LabelAction, QStringLiteral("Метка файловой системы…"), "menu_rename",
                      QStringLiteral("Изменить метку ФС")),
           makeAction(NameAction, QStringLiteral("Имя раздела…"), "", QStringLiteral("Имя раздела в таблице GPT")),
           makeAction(TypeAction, QStringLiteral("Тип и флаги…"), "menu_settings",
                      QStringLiteral("Тип раздела и флаги в таблице разделов")),
           makeAction(UuidAction, QStringLiteral("Новый UUID"), "", QStringLiteral("Новый UUID файловой системы")),
           nullptr,
           makeAction(TableAction, QStringLiteral("Новая таблица разделов…"), "info_storage",
                      QStringLiteral("Создать на выбранном диске пустую таблицу GPT или MBR"))});
    group(QStringLiteral("Подключение"), "menu_folder",
          {makeAction(MountAction, QStringLiteral("Подключить"), "menu_folder",
                      QStringLiteral("Подключить раздел сразу (по /etc/fstab или в выбранную точку)")),
           makeAction(UnmountAction, QStringLiteral("Отключить"), "menu_hide",
                      QStringLiteral("Отключить раздел или подкачку сразу")),
           nullptr,
           makeAction(MoveAction, QStringLiteral("Перенести папку сюда…"), "menu_import",
                      QStringLiteral("Скопировать папку системы (например /home) на раздел и подключать его вместо неё "
                                     "(в режиме обслуживания)"))});
    m_toolbar->addAction(makeAction(EfiAction, QStringLiteral("Загрузка EFI…"), "info_cpu",
                                    QStringLiteral("Записи загрузки UEFI хоста: порядок, создание, изменение и восстановление")));
    const auto recoveryItem = [this](recovery::Command command, const QString &text, const char *icon) {
        auto *item = new QAction(icons::icon(QLatin1String(icon)), text, this);
        item->setProperty("dnoIconKey", QLatin1String(icon));
        item->setData(int(command));
        return item;
    };
    auto *fromFile = recoveryItem(recovery::Install, QStringLiteral("Установить другой образ EFI из файла…"), "menu_folder");
    fromFile->setProperty("chooseEfi", true);
    auto *direct = recoveryItem(recovery::Connect, QStringLiteral("Подключиться по IP"), "info_connected");
    // Не команда Recovery (data -1): окно журналов заданий и сеансов.
    m_logsAction = new QAction(icons::icon(QStringLiteral("menu_file")), QStringLiteral("Журналы DNO Recovery на хосте…"), this);
    m_logsAction->setProperty("dnoIconKey", QStringLiteral("menu_file"));
    m_logsAction->setData(-1);
    m_logsAction->setToolTip(QStringLiteral("Журналы заданий DNO Recovery и сеансов Recovery на разделе EFI хоста"));
    direct->setToolTip(QStringLiteral("Подключиться к уже загруженному Recovery без перезагрузки хоста"));
    m_recoveryMenu = group(QStringLiteral("DNO Recovery"), "recovery",
          {direct,
           recoveryItem(recovery::Boot, QStringLiteral("Перезагрузить в DNO Recovery…"), "veyon_reboot"),
           recoveryItem(recovery::Iso, QStringLiteral("Запустить установку МОС из ISO по сети…"), "info_disk"),
           nullptr,
           recoveryItem(recovery::Status, QStringLiteral("Проверить установку и свободное место"), "scan_analyze"),
           m_logsAction,
           recoveryItem(recovery::Install, QStringLiteral("Установить или обновить штатный образ…"), "recovery"),
           fromFile,
           recoveryItem(recovery::Rollback, QStringLiteral("Восстановить предыдущую версию…"), "snapshot_restore"),
           nullptr,
           recoveryItem(recovery::Remove, QStringLiteral("Удалить DNO Recovery…"), "menu_delete")});
    connect(m_recoveryMenu, &QMenu::triggered, this, &PartitionEditorDialog::runRecovery);
    if (m_recoveryOnly) {
        m_recoveryEntry = new QWidget;
        auto *buttons = new QHBoxLayout(m_recoveryEntry);
        buttons->setContentsMargins(0, 0, 0, 0);
        for (auto *item : m_recoveryMenu->actions()) {
            if (item != direct && item->data().toInt() != recovery::Boot)
                continue;
            auto *button = new QToolButton;
            button->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
            item->setIconText(item->data().toInt() != recovery::Boot ? item->text()
                                                                     : QStringLiteral("Перезагрузить в Recovery…"));
            button->setDefaultAction(item);
            buttons->addWidget(button);
        }
        buttons->addStretch();
        layout->addWidget(m_recoveryEntry);
    }
    m_toolbar->addAction(makeAction(AgentAction, QStringLiteral("Режим обслуживания…"), "info_memory",
                                    QStringLiteral("Собрать временную среду на хосте и загрузить её через GRUB или kexec. "
                                                   "Установка DNO Recovery не требуется.")));
    // Плашка режима обслуживания: хост работает из памяти, кнопка возвращает его в систему.
    m_agentBar = new QFrame;
    static_cast<QFrame *>(m_agentBar)->setFrameShape(QFrame::StyledPanel);
    auto *agentLayout = new QHBoxLayout(m_agentBar);
    agentLayout->setContentsMargins(8, 4, 4, 4);
    m_agentText = new QLabel;
    m_agentText->setWordWrap(true);
    m_agentText->setTextInteractionFlags(Qt::TextSelectableByMouse);
    agentLayout->addWidget(m_agentText, 1);
    m_agentConsole = new QPushButton(icons::icon(QStringLiteral("menu_vnc")), QStringLiteral("Экран консоли"));
    m_agentConsole->setProperty("dnoIconKey", QStringLiteral("menu_vnc"));
    m_agentConsole->setToolTip(QStringLiteral("Консоль DNO Recovery хоста по VNC. Установка МОС, запущенная с консоли "
                                              "по сети, продолжается в том же окне"));
    agentLayout->addWidget(m_agentConsole);
    connect(m_agentConsole, &QPushButton::clicked, this, &PartitionEditorDialog::openRecoveryConsole);
    m_agentLeave = new QPushButton(QStringLiteral("Вернуться в систему"));
    agentLayout->addWidget(m_agentLeave);
    connect(m_agentLeave, &QPushButton::clicked, this, &PartitionEditorDialog::leaveAgent);
    m_agentBar->hide();
    layout->addWidget(m_agentBar);
    layout->addWidget(m_toolbar);
    // Действия очереди - у правого края панели, «Применить» - с подписью.
    auto *spacer = new QWidget;
    spacer->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    toolbar->addWidget(spacer);
    // «Отменить»: последняя операция очереди убирается и с полос.
    QAction *undo = makeAction(UndoAction, QStringLiteral("Отменить"), "ve_undo",
                               QStringLiteral("Убрать последнюю операцию из очереди (Ctrl+Z)"));
    undo->setShortcut(QKeySequence::Undo);
    undo->setShortcutContext(Qt::WidgetWithChildrenShortcut);
    addAction(undo);
    toolbar->addAction(undo);
    toolbar->addAction(makeAction(ClearAction, QStringLiteral("Очистить"), "menu_uncheck_all",
                                  QStringLiteral("Убрать все операции из очереди")));
    toolbar->addLabeledAction(makeAction(ApplyAction, QStringLiteral("Применить"), "result_success",
                                         QStringLiteral("Выполнить очередь операций на хосте")));

    connect(action(CreateAction), &QAction::triggered, this, &PartitionEditorDialog::createPartition);
    connect(action(DeleteAction), &QAction::triggered, this, &PartitionEditorDialog::deletePartition);
    connect(action(ResizeAction), &QAction::triggered, this, &PartitionEditorDialog::resizePartition);
    connect(action(FormatAction), &QAction::triggered, this, &PartitionEditorDialog::formatPartition);
    connect(action(LabelAction), &QAction::triggered, this, &PartitionEditorDialog::editLabel);
    connect(action(NameAction), &QAction::triggered, this, &PartitionEditorDialog::editName);
    connect(action(TypeAction), &QAction::triggered, this, &PartitionEditorDialog::editTypeFlags);
    connect(action(UuidAction), &QAction::triggered, this, &PartitionEditorDialog::newUuid);
    connect(action(CheckAction), &QAction::triggered, this, &PartitionEditorDialog::checkPartition);
    connect(action(MoveAction), &QAction::triggered, this, &PartitionEditorDialog::moveFolder);
    connect(action(RestoreAction), &QAction::triggered, this, &PartitionEditorDialog::restoreImage);
    connect(action(SaveImageAction), &QAction::triggered, this, &PartitionEditorDialog::saveImage);
    connect(action(MountAction), &QAction::triggered, this, &PartitionEditorDialog::mountPartition);
    connect(action(UnmountAction), &QAction::triggered, this, &PartitionEditorDialog::unmountPartition);
    connect(action(TableAction), &QAction::triggered, this, &PartitionEditorDialog::newTable);
    connect(action(UndoAction), &QAction::triggered, this, &PartitionEditorDialog::undoOperation);
    connect(action(ClearAction), &QAction::triggered, this, &PartitionEditorDialog::clearOperations);
    connect(action(ApplyAction), &QAction::triggered, this, &PartitionEditorDialog::applyQueue);
    connect(action(RefreshAction), &QAction::triggered, this, &PartitionEditorDialog::startInspect);
    connect(action(EfiAction), &QAction::triggered, this, &PartitionEditorDialog::openEfiBoot);
    connect(action(AgentAction), &QAction::triggered, this, &PartitionEditorDialog::enterAgent);

    m_bar = new PartitionBarWidget;
    m_bar->setContextMenuPolicy(Qt::CustomContextMenu);
    m_barScroll = new QScrollArea;
    m_barScroll->setWidget(m_bar);
    m_barScroll->setWidgetResizable(true);
    m_barScroll->setFrameShape(QFrame::NoFrame);
    m_barScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_barScroll->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    layout->addWidget(m_barScroll);
    connect(m_bar, &PartitionBarWidget::segmentClicked, this, &PartitionEditorDialog::selectKey);
    // Край раздела, перетащенный мышью: изменение размера и места в очередь.
    connect(m_bar, &PartitionBarWidget::segmentResized, this, [this](const QString &key, qint64 start, qint64 size) {
        if (isRunning())
            return;
        addOperation({{QStringLiteral("op"), QStringLiteral("resize")}, {QStringLiteral("part"), key},
                      {QStringLiteral("start"), start}, {QStringLiteral("size"), size}});
    });
    connect(m_bar, &QWidget::customContextMenuRequested, this, [this](const QPoint &pos) {
        const QString key = m_bar->keyAt(pos);
        if (key.isEmpty())
            return;
        selectKey(key);
        showMenu(m_bar->mapToGlobal(pos));
    });

    m_vsplit = new QSplitter(Qt::Vertical);
    m_table = new QTreeWidget;
    m_table->setColumnCount(ColumnCount);
    m_table->setHeaderLabels({QStringLiteral("Раздел"), QStringLiteral("ФС"), QStringLiteral("Метка"),
                              QStringLiteral("Размер"), QStringLiteral("Занято"), QStringLiteral("Подключён"),
                              QStringLiteral("Тип и имя"), QStringLiteral("Флаги")});
    m_table->setUniformRowHeights(true);
    m_table->setAlternatingRowColors(true);
    m_table->setContextMenuPolicy(Qt::CustomContextMenu);
    m_table->header()->setStretchLastSection(true);
    m_table->setColumnWidth(NameColumn, 220);
    connect(m_table, &QTreeWidget::currentItemChanged, this, [this](QTreeWidgetItem *item) {
        if (m_syncing || !item)
            return;
        // Таблица не перестраивается из своего же сигнала: меняются только полосы и действия.
        m_selected = item->data(NameColumn, KeyRole).toString();
        refreshSelection();
    });
    connect(m_table, &QWidget::customContextMenuRequested, this, [this](const QPoint &pos) {
        if (QTreeWidgetItem *item = m_table->itemAt(pos)) {
            selectKey(item->data(NameColumn, KeyRole).toString());
            showMenu(m_table->viewport()->mapToGlobal(pos));
        }
    });
    connect(m_table, &QTreeWidget::itemDoubleClicked, this, [this](QTreeWidgetItem *item) {
        const QString key = item->data(NameColumn, KeyRole).toString();
        if (key.startsWith(QLatin1String("free:")) && action(CreateAction)->isEnabled())
            createPartition();
        else if (!key.startsWith(QLatin1String("disk:")) && action(ResizeAction)->isEnabled())
            resizePartition();
    });
    m_vsplit->addWidget(m_table);

    auto *lower = new QWidget;
    auto *lowerLayout = new QVBoxLayout(lower);
    lowerLayout->setContentsMargins(0, 0, 0, 0);
    m_hint = new HintLabel;
    m_hint->setWordWrap(true);
    m_hint->hide();
    lowerLayout->addWidget(m_hint);
    m_tabs = new QTabWidget;
    m_queue = new QListWidget;
    m_queue->setWordWrap(true);
    m_log = new QPlainTextEdit;
    m_log->setReadOnly(true);
    m_log->setMaximumBlockCount(5000);
    m_tabs->addTab(m_queue, QStringLiteral("Очередь"));
    m_tabs->addTab(m_log, QStringLiteral("Журнал"));
    // Где выполнить очередь: на системе или заданием DNO Recovery.
    auto *modeBox = new QWidget;
    auto *modeLayout = new QHBoxLayout(modeBox);
    modeLayout->setContentsMargins(4, 0, 0, 2);
    modeLayout->addWidget(new QLabel(QStringLiteral("Выполнить:")));
    m_mode = new QComboBox;
    m_mode->addItem(QStringLiteral("На работающей системе"), QStringLiteral("system"));
    m_mode->addItem(QStringLiteral("В DNO Recovery (с перезагрузкой)"), QStringLiteral("recovery"));
    m_mode->setToolTip(QStringLiteral(
        "На работающей системе: очередь выполняется сразу, занятые системой разделы (/, /usr, /var, подкачка) "
        "не меняются.\nВ DNO Recovery: хост перезагружается в DNO Recovery, выполняет очередь сам, без связи с "
        "программой, и возвращается в систему; так меняются и системные разделы. DNO Recovery, которого на хосте нет, "
        "ставится перед заданием."));
    modeLayout->addWidget(m_mode);
    modeBox->setVisible(!m_recoveryOnly);
    m_tabs->setCornerWidget(modeBox, Qt::TopRightCorner);
    connect(m_mode, &QComboBox::currentIndexChanged, this, [this] {
        if (m_syncing)
            return;
        m_settings->setValue(QStringLiteral("mode"), m_mode->currentData().toString());
        requestPreview();
        updateActions();
    });
    lowerLayout->addWidget(m_tabs, 1);
    m_vsplit->addWidget(lower);
    m_vsplit->setStretchFactor(0, 3);
    m_vsplit->setStretchFactor(1, 2);
    layout->addWidget(m_vsplit, 1);
    return right;
}

void PartitionEditorDialog::setEmbedded()
{
    m_embedded = true;
    setWindowFlags(Qt::Widget);
    setWindowState(Qt::WindowNoState);
    setSizeGripEnabled(false);
    if (layout())
        layout()->setContentsMargins(0, 0, 0, 0);
    // QDialog::showEvent иначе двигает виджет, как окно, к центру родителя.
    setAttribute(Qt::WA_Moved);
    // Минимальный размер задаёт окно-владелец.
    setMinimumSize(0, 0);
    m_closeRow->hide();
}

// --- Хост и анализ ---------------------------------------------------------------------------

void PartitionEditorDialog::hostChanged()
{
    const QString iid = m_hosts->singleCheckedIid();
    if (iid == m_iid)
        return;
    if (isRunning()) {
        // Работа с прежним хостом идёт: выбор применится после неё.
        m_hostTimer->start();
        return;
    }
    if (!m_ops.isEmpty()) {
        const auto answer = QMessageBox::question(
            this, windowTitleText,
            QStringLiteral("В очереди %1 операций для прежнего хоста. Убрать их и открыть другой хост?").arg(m_ops.size()),
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
        if (answer != QMessageBox::Yes) {
            m_syncing = true;
            if (QStandardItem *item = m_hosts->hostItem(m_iid))
                item->setCheckState(Qt::Checked);
            m_syncing = false;
            return;
        }
    }
    m_iid = iid;
    ++m_previewSeq;
    m_inspect = {};
    m_fingerprint.clear();
    m_preview = {};
    m_ops = {};
    m_selected.clear();
    m_log->clear();
    rebuild();
    loadJobs();
    const auto agent = m_agents.value(iid);
    if (iid.isEmpty() || (m_recoveryOnly && !agent.isEmpty() && !recoveryReady())
        || str(agent, "state") == recovery::waiting) {
        m_tabs->setCurrentWidget(m_log);
        m_status->setText(iid.isEmpty() ? QStringLiteral("Отметьте хост")
                          : str(agent, "method") == QLatin1String("recovery") ? str(agent, "phase")
                          : QStringLiteral("Хост уже в режиме обслуживания. Откройте редактор разделов."));
    } else
        startInspect();
}

bool PartitionEditorDialog::recoveryReady() const
{
    const auto agent = m_agents.value(m_iid);
    return str(agent, "method") == QLatin1String("recovery") && str(agent, "state") == QLatin1String("ready");
}

bool PartitionEditorDialog::startInspect()
{
    if (m_iid.isEmpty() || isRunning() || (m_recoveryOnly && !m_agents.value(m_iid).isEmpty() && !recoveryReady())
        || str(m_agents.value(m_iid), "state") == recovery::waiting)
        return false;
    const QString runId = QUuid::createUuid().toString(QUuid::Id128);
    setRunning(runId, QStringLiteral("inspect"));
    m_status->setText(QStringLiteral("Анализ разметки…"));
    m_connection->request("POST", QStringLiteral("/partitions/runs"),
                          QJsonObject{{QStringLiteral("run_id"), runId}, {QStringLiteral("action"), QStringLiteral("inspect")},
                                      {QStringLiteral("iid"), m_iid}},
                          {}, this, [this, runId](const ApiResult &result) {
                              if (result.ok || runId != m_runId)
                                  return;
                              m_status->setText(QStringLiteral("Анализ не запущен: %1").arg(result.message));
                              setRunning({}, {});
                          });
    return true;
}

void PartitionEditorDialog::applyInspect(const QString &iid, const QJsonObject &inspect, const QString &fingerprint)
{
    if (iid != m_iid) {
        // Данные пришли не от окна (тесты, снимки): хост отмечается в дереве.
        m_syncing = true;
        if (QStandardItem *item = m_hosts->hostItem(iid))
            item->setCheckState(Qt::Checked);
        m_syncing = false;
        m_iid = iid;
        m_ops = {};
    }
    m_hostTimer->stop();
    const bool changed = !m_fingerprint.isEmpty() && fingerprint != m_fingerprint;
    m_inspect = inspect;
    m_fingerprint = fingerprint;
    if (changed && !m_ops.isEmpty())
        appendLog(QStringLiteral("Разметка хоста изменилась: очередь проверена заново"));
    requestPreview();
}

void PartitionEditorDialog::requestPreview()
{
    if (m_iid.isEmpty() || m_inspect.isEmpty())
        return;
    const int seq = ++m_previewSeq;
    QJsonObject body{{QStringLiteral("iid"), m_iid}, {QStringLiteral("operations"), m_ops}};
    if (jobMode())
        body.insert(QStringLiteral("mode"), QStringLiteral("recovery"));
    m_connection->request("POST", QStringLiteral("/partitions/preview"), body, {}, this,
                          [this, seq](const ApiResult &result) {
                              if (seq != m_previewSeq)
                                  return;
                              if (result.ok) {
                                  applyPreview(result.object());
                              } else if (result.code == QLatin1String("stale") && !isRunning()) {
                                  // Ядро забыло анализ (срок хранения): разметка читается заново.
                                  startInspect();
                              } else {
                                  m_status->setText(QStringLiteral("Очередь не проверена: %1").arg(result.message));
                              }
                          });
}

void PartitionEditorDialog::applyPreview(const QJsonObject &preview)
{
    m_preview = preview;
    const QString reason = str(preview, "recovery_reason");
    if (!isRunning()) {
        const bool ok = preview.value(QStringLiteral("ok")).toBool(true);
        QString text = m_ops.isEmpty() ? QStringLiteral("Разметка прочитана")
                       : ok             ? QStringLiteral("Операций в очереди: %1").arg(m_ops.size())
                                        : QStringLiteral("В очереди ошибка: исправьте или отмените операцию");
        if (!jobMode() && !m_recoveryOnly && !ok && preview.value(QStringLiteral("offline_ok")).toBool())
            text = QStringLiteral("На работающей системе очередь не выполнить: выберите «Выполнить: В DNO Recovery»");
        else if (jobMode() && !reason.isEmpty())
            text = reason;
        m_status->setText(text);
    }
    rebuild();
    // Задание требует проверенного DNO Recovery: проверка запускается сама, один раз на хост.
    if (jobMode() && !preview.value(QStringLiteral("recovery_checked")).toBool(true)
        && !m_recoveryChecked.contains(m_iid))
        startRecoveryCheck();
}

// --- Вид ---------------------------------------------------------------------------------------

QJsonObject PartitionEditorDialog::diskOf(const QString &key) const
{
    for (const QJsonValue &value : m_preview.value(QStringLiteral("disks")).toArray()) {
        const QJsonObject disk = value.toObject();
        const QString path = str(disk, "path");
        if (key == QLatin1String("disk:") + path || key.startsWith(QLatin1String("free:") + path + QLatin1Char(':')))
            return disk;
        for (const QJsonValue &part : disk.value(QStringLiteral("partitions")).toArray()) {
            if (str(part.toObject(), "key") == key)
                return disk;
        }
    }
    return {};
}

QJsonObject PartitionEditorDialog::selectedPartition() const
{
    for (const QJsonValue &part : diskOf(m_selected).value(QStringLiteral("partitions")).toArray()) {
        if (str(part.toObject(), "key") == m_selected)
            return part.toObject();
    }
    return {};
}

QJsonObject PartitionEditorDialog::selectedFree() const
{
    for (const QJsonValue &free : diskOf(m_selected).value(QStringLiteral("free")).toArray()) {
        if (str(free.toObject(), "key") == m_selected)
            return free.toObject();
    }
    return {};
}

QString PartitionEditorDialog::selectedKey() const
{
    return m_selected;
}

void PartitionEditorDialog::selectKey(const QString &key)
{
    m_selected = key;
    const bool was = m_syncing;
    m_syncing = true;
    for (QTreeWidgetItemIterator it(m_table); *it; ++it) {
        if ((*it)->data(NameColumn, KeyRole).toString() == key) {
            m_table->setCurrentItem(*it);
            m_table->scrollToItem(*it);
            break;
        }
    }
    m_syncing = was;
    refreshSelection();
}

void PartitionEditorDialog::refreshSelection()
{
    for (PartitionDisk &disk : m_barDisks) {
        for (PartitionSegment &segment : disk.segments)
            segment.selected = segment.key == m_selected;
    }
    m_bar->setDisks(m_barDisks);
    updateActions();
}

void PartitionEditorDialog::fitBars()
{
    // Полосы не сжимаются под таблицу и очередь: высота по содержимому, до трёх дисков без прокрутки,
    // дальше - прокрутка внутри области.
    const int rows = std::max<qsizetype>(1, m_barDisks.size());
    const int full = m_bar->sizeHint().height();
    const int perRow = full / rows;
    const int shown = rows <= 3 ? full : perRow * 3 + perRow / 2;
    m_barScroll->setVerticalScrollBarPolicy(rows <= 3 ? Qt::ScrollBarAlwaysOff : Qt::ScrollBarAsNeeded);
    m_barScroll->setFixedHeight(shown);
}

void PartitionEditorDialog::rebuild()
{
    const QString host = m_names.value(m_iid, m_iid);
    const QString hostname = str(m_inspect, "hostname");
    m_title->setText(m_iid.isEmpty() ? QStringLiteral("Хост не выбран")
                     : hostname.isEmpty() || hostname == host ? QStringLiteral("Хост: %1").arg(host)
                                                              : QStringLiteral("Хост: %1 (%2)").arg(host, hostname));
    updateAgentBar();
    const QJsonArray disks = m_preview.value(QStringLiteral("disks")).toArray();
    // Выбор, которого больше нет (раздел удалён очередью), переходит на диск.
    if (!m_selected.isEmpty() && diskOf(m_selected).isEmpty())
        m_selected.clear();
    if (m_selected.isEmpty() && !disks.isEmpty())
        m_selected = QLatin1String("disk:") + str(disks.first().toObject(), "path");

    QList<PartitionDisk> bars;
    m_table->clear();
    QTreeWidgetItem *current = nullptr;
    const QColor muted = HintLabel::hintColor(palette());
    for (const QJsonValue &value : disks) {
        const QJsonObject disk = value.toObject();
        const QString path = str(disk, "path");
        const QString table = str(disk, "table");
        const QString tableText = table == QLatin1String("gpt") ? QStringLiteral("GPT")
                                  : table == QLatin1String("dos") ? QStringLiteral("MBR")
                                                                  : QStringLiteral("нет таблицы");
        PartitionDisk bar;
        bar.size = num(disk, "size");
        bar.title = QStringLiteral("%1  %2  %3  %4").arg(path, str(disk, "model"), sizeText(bar.size), tableText).simplified();
        auto *diskItem = new QTreeWidgetItem(m_table);
        diskItem->setText(NameColumn, path);
        diskItem->setText(FsColumn, tableText);
        diskItem->setText(LabelColumn, str(disk, "model"));
        diskItem->setText(SizeColumn, sizeText(bar.size));
        diskItem->setIcon(NameColumn, icons::icon(QStringLiteral("info_storage")));
        diskItem->setData(NameColumn, KeyRole, QLatin1String("disk:") + path);
        QFont bold = diskItem->font(NameColumn);
        bold.setBold(true);
        diskItem->setFont(NameColumn, bold);
        if (!str(disk, "reason").isEmpty())
            diskItem->setToolTip(NameColumn, str(disk, "reason"));
        if (m_selected == QLatin1String("disk:") + path)
            current = diskItem;

        struct Row {
            qint64 start;
            QJsonObject item;
            bool free;
        };
        QList<Row> rows;
        for (const QJsonValue &part : disk.value(QStringLiteral("partitions")).toArray())
            rows.append({num(part.toObject(), "start"), part.toObject(), false});
        for (const QJsonValue &free : disk.value(QStringLiteral("free")).toArray())
            rows.append({num(free.toObject(), "start"), free.toObject(), true});
        std::sort(rows.begin(), rows.end(), [](const Row &a, const Row &b) { return a.start < b.start; });
        for (const Row &row : std::as_const(rows)) {
            const QJsonObject &item = row.item;
            const QString key = str(item, "key");
            auto *line = new QTreeWidgetItem(diskItem);
            line->setData(NameColumn, KeyRole, key);
            PartitionSegment segment;
            segment.key = key;
            segment.start = row.start;
            segment.size = num(item, "size");
            segment.selected = key == m_selected;
            if (row.free) {
                line->setText(NameColumn, QStringLiteral("свободно"));
                line->setText(SizeColumn, sizeText(segment.size));
                for (int column = 0; column < ColumnCount; ++column)
                    line->setForeground(column, muted);
                segment.kind = PartitionSegment::Free;
                segment.text = sizeText(segment.size);
                segment.toolTip = QStringLiteral("Свободно %1").arg(sizeText(segment.size));
            } else {
                const bool isNew = item.value(QStringLiteral("new")).toBool();
                const QString fstype = str(item, "fstype");
                const QStringList mounts = item.value(QStringLiteral("mountpoints")).toVariant().toStringList();
                const QStringList pending = item.value(QStringLiteral("pending")).toVariant().toStringList();
                const QStringList flags = item.value(QStringLiteral("flags")).toVariant().toStringList();
                const qint64 used = item.value(QStringLiteral("used")).isDouble() ? num(item, "used") : -1;
                QString name = str(item, "path");
                if (isNew)
                    name += QStringLiteral(" (новый)");
                line->setText(NameColumn, name);
                line->setText(FsColumn, fsTitle(fstype));
                line->setText(LabelColumn, str(item, "label"));
                line->setText(SizeColumn, sizeText(segment.size));
                line->setText(UsedColumn, used >= 0 && !isNew ? sizeText(used) : QString());
                QStringList shown = mounts;
                if (item.value(QStringLiteral("swap_active")).toBool())
                    shown.append(QStringLiteral("[SWAP]"));
                line->setText(MountColumn, shown.join(QStringLiteral(", ")));
                QString type = str(item, "type_name");
                if (!str(item, "name").isEmpty())
                    type += QStringLiteral(", «%1»").arg(str(item, "name"));
                line->setText(TypeColumn, type);
                line->setText(FlagsColumn, flags.join(QStringLiteral(", ")));
                QStringList tip{QStringLiteral("%1, %2, %3").arg(str(item, "path"), fsTitle(fstype), sizeText(segment.size))};
                if (!str(item, "label").isEmpty())
                    tip.append(QStringLiteral("Метка: %1").arg(str(item, "label")));
                if (!str(item, "uuid").isEmpty())
                    tip.append(QStringLiteral("UUID: %1").arg(str(item, "uuid")));
                if (!shown.isEmpty())
                    tip.append(QStringLiteral("Подключён: %1").arg(shown.join(QStringLiteral(", "))));
                if (!str(item, "fstab_mount").isEmpty())
                    tip.append(QStringLiteral("В /etc/fstab: %1").arg(str(item, "fstab_mount")));
                const QStringList sessions = item.value(QStringLiteral("sessions")).toVariant().toStringList();
                if (!sessions.isEmpty())
                    tip.append(QStringLiteral("Пользователи: %1").arg(cloneNamesText(sessions)));
                const QStringList users = item.value(QStringLiteral("users")).toVariant().toStringList();
                if (!users.isEmpty())
                    tip.append(QStringLiteral("Используют: %1").arg(cloneNamesText(users)));
                if (!pending.isEmpty())
                    tip.append(QStringLiteral("В очереди: ") + pending.join(QStringLiteral("; ")));
                for (int column = 0; column < ColumnCount; ++column)
                    line->setToolTip(column, tip.join(QLatin1Char('\n')));
                if (!pending.isEmpty() || isNew) {
                    QFont italic = line->font(NameColumn);
                    italic.setItalic(true);
                    for (int column = 0; column < ColumnCount; ++column)
                        line->setFont(column, italic);
                }
                if (!mounts.isEmpty() || item.value(QStringLiteral("swap_active")).toBool())
                    line->setIcon(NameColumn, icons::icon(QStringLiteral("menu_folder")));
                segment.kind = isNew ? PartitionSegment::Created : PartitionSegment::Partition;
                segment.fstype = fstype;
                segment.used = isNew ? -1 : used;
                segment.unavailable = item.value(QStringLiteral("extended")).toBool()
                                      || !item.value(QStringLiteral("holders")).toArray().isEmpty();
                segment.replaced = !pending.isEmpty() && !isNew;
                segment.text = QStringLiteral("%1 %2").arg(name.section(QLatin1Char('/'), -1), fsTitle(fstype));
                // Пределы перетаскивания краёв - те же, что у окна «Размер и место».
                const QJsonObject actions = item.value(QStringLiteral("actions")).toObject();
                const QJsonObject info = actions.value(QStringLiteral("resize_info")).toObject();
                if (str(actions, "resize").isEmpty() && !info.isEmpty() && !segment.unavailable) {
                    segment.movable = info.value(QStringLiteral("move")).toBool();
                    segment.minStart = segment.movable ? num(info, "min_start") : segment.start;
                    segment.maxEnd = num(info, "max_end");
                    segment.minSize = std::max<qint64>(Mib, num(info, "min_size"));
                    segment.maxSize = num(info, "max_size");
                    if (!segment.movable)
                        segment.maxEnd = std::min(segment.maxEnd, segment.start + std::max(segment.maxSize, segment.size));
                    segment.resizable = segment.movable || segment.minSize < segment.maxSize;
                    if (segment.resizable)
                        tip.append(QStringLiteral("Край раздела можно перетащить мышью"));
                }
                segment.toolTip = tip.join(QLatin1Char('\n'));
            }
            bar.segments.append(segment);
            if (key == m_selected)
                current = line;
        }
        // Диск без разделов и без свободного места (ФС, LVM или RAID на всём диске) рисуется одной
        // полосой во весь диск: иначе его нельзя выбрать на полосе.
        if (bar.segments.isEmpty()) {
            PartitionSegment whole;
            whole.key = QLatin1String("disk:") + path;
            whole.size = bar.size;
            whole.fstype = str(disk, "fstype");
            whole.unavailable = true;
            whole.selected = whole.key == m_selected;
            whole.text = whole.fstype.isEmpty() ? QStringLiteral("весь диск") : fsTitle(whole.fstype);
            QString tip = str(disk, "table_reason");
            if (tip.isEmpty())
                tip = str(disk, "reason");
            whole.toolTip = tip.isEmpty() ? QStringLiteral("%1, %2").arg(path, sizeText(bar.size)) : tip;
            bar.segments.append(whole);
        }
        bars.append(bar);
    }
    m_table->expandAll();
    if (current) {
        const bool was = m_syncing;
        m_syncing = true;
        m_table->setCurrentItem(current);
        m_table->scrollToItem(current);
        m_syncing = was;
    }
    m_barDisks = bars;
    m_bar->setDisks(bars);
    fitBars();
    m_bar->setPlaceholder(m_iid.isEmpty() ? QStringLiteral("Отметьте хост в дереве слева")
                          : isRunning()    ? QStringLiteral("Чтение разметки…")
                                           : QStringLiteral("Разметка не прочитана"));

    // Очередь: текст операции, предупреждения, ошибка проверки.
    m_queue->clear();
    const QJsonArray checked = m_preview.value(QStringLiteral("operations")).toArray();
    for (int index = 0; index < m_ops.size(); ++index) {
        const QJsonObject info = index < checked.size() ? checked.at(index).toObject() : QJsonObject();
        QString text = str(info, "text");
        if (text.isEmpty())
            text = QStringLiteral("Операция %1").arg(str(m_ops.at(index).toObject(), "op"));
        auto *item = new QListWidgetItem(QStringLiteral("%1. %2").arg(index + 1).arg(text), m_queue);
        QStringList tip = info.value(QStringLiteral("warnings")).toVariant().toStringList();
        const QString error = str(info, "error");
        if (!error.isEmpty()) {
            item->setText(item->text() + QStringLiteral(": ") + error);
            item->setIcon(icons::icon(QStringLiteral("result_failure")));
            tip.prepend(error);
        } else if (!tip.isEmpty()) {
            item->setIcon(icons::icon(QStringLiteral("result_warning")));
        } else {
            item->setIcon(icons::icon(QStringLiteral("result_pending")));
        }
        item->setToolTip(tip.join(QLatin1Char('\n')));
    }
    m_tabs->setTabText(0, m_ops.isEmpty() ? QStringLiteral("Очередь") : QStringLiteral("Очередь (%1)").arg(m_ops.size()));

    QStringList hints = m_inspect.value(QStringLiteral("warnings")).toVariant().toStringList();
    QStringList warnings;
    for (const QJsonValue &value : checked)
        warnings += value.toObject().value(QStringLiteral("warnings")).toVariant().toStringList();
    warnings.removeDuplicates();
    hints += warnings;
    m_hint->setText(hints.join(QLatin1Char('\n')));
    m_hint->setVisible(!hints.isEmpty());
    updateActions();
}

void PartitionEditorDialog::updateActions()
{
    const bool running = isRunning();
    m_installerScreen->setEnabled(!m_iid.isEmpty() && (!running || m_runAction == recovery::commands.at(recovery::Iso)));
    const bool waiting = str(m_agents.value(m_iid), "state") == recovery::waiting;
    const bool loaded = !waiting && !m_preview.isEmpty()
                        && (!m_recoveryOnly || recoveryReady() || m_agents.value(m_iid).isEmpty());
    const QJsonObject part = selectedPartition();
    const QJsonObject free = selectedFree();
    const QJsonObject disk = diskOf(m_selected);
    const QJsonObject actions = part.value(QStringLiteral("actions")).toObject();
    const auto set = [this, running, loaded](Action id, bool applicable, const QString &reason) {
        QAction *item = action(id);
        const QString base = item->property("dnoBaseTip").toString();
        item->setEnabled(!running && loaded && applicable && reason.isEmpty());
        item->setToolTip(applicable && !reason.isEmpty() ? base + QLatin1Char('\n') + reason : base);
    };
    const bool isPart = !part.isEmpty();
    const bool isDisk = m_selected.startsWith(QLatin1String("disk:")) && !disk.isEmpty();
    const auto reason = [&](const char *name) { return str(actions, name); };
    QString createReason = str(free, "create");
    set(CreateAction, !free.isEmpty(), createReason);
    set(DeleteAction, isPart, reason("delete"));
    set(ResizeAction, isPart, reason("resize"));
    set(FormatAction, isPart, reason("format"));
    set(LabelAction, isPart, reason("label"));
    set(NameAction, isPart, reason("name"));
    set(TypeAction, isPart, reason("type"));
    set(UuidAction, isPart, reason("uuid"));
    set(CheckAction, isPart, reason("check"));
    // Подключение и отключение выполняются сразу: с очередью - только после неё.
    const QString queued = m_ops.isEmpty() ? QString() : QStringLiteral("Сначала примените или очистите очередь");
    set(MountAction, isPart, reason("mount").isEmpty() ? queued : reason("mount"));
    set(UnmountAction, isPart, reason("unmount").isEmpty() ? queued : reason("unmount"));
    set(MoveAction, isPart, reason("move"));
    const bool imageBlocked = !m_agents.value(m_iid).isEmpty() && !recoveryReady();
    QString restoreReason;
    if (imageBlocked)
        restoreReason = QStringLiteral("В режиме обслуживания недоступно: верните хост в систему");
    else if (!m_ops.isEmpty())
        restoreReason = queued;
    else if (isPart && part.value(QStringLiteral("extended")).toBool())
        restoreReason = QStringLiteral("Расширенный раздел");
    else if (!free.isEmpty() && !createReason.isEmpty())
        restoreReason = createReason;
    set(RestoreAction, isPart || !free.isEmpty() || isDisk, restoreReason);
    // Для сохранения нужна уже применённая разметка.
    QString saveReason;
    if (imageBlocked)
        saveReason = QStringLiteral("В режиме обслуживания недоступно: верните хост в систему");
    else if (!m_ops.isEmpty())
        saveReason = queued;
    else if (isPart && part.value(QStringLiteral("extended")).toBool())
        saveReason = QStringLiteral("Расширенный раздел");
    else if (isPart && part.value(QStringLiteral("new")).toBool())
        saveReason = QStringLiteral("Раздел ещё не создан");
    else if (isPart && (str(part, "fstype").isEmpty() || str(part, "fstype") == QLatin1String("swap")))
        saveReason = QStringLiteral("На разделе нет файловой системы с данными");
    else if (isDisk) {
        const QJsonArray parts = disk.value(QStringLiteral("partitions")).toArray();
        const bool data = std::any_of(parts.begin(), parts.end(), [](const QJsonValue &value) {
            const QString fstype = value.toObject().value(QStringLiteral("fstype")).toString();
            return !fstype.isEmpty() && fstype != QLatin1String("swap");
        });
        if (!data)
            saveReason = QStringLiteral("На диске нет разделов с данными");
    }
    set(SaveImageAction, isPart || isDisk, saveReason);
    m_bar->setInteractive(!running && loaded);
    set(TableAction, !disk.isEmpty(), str(disk, "table_reason"));
    set(EfiAction, true, QString());
    const QJsonObject support = m_inspect.value(QStringLiteral("agent_support")).toObject();
    QString agentReason;
    if (!m_agents.value(m_iid).isEmpty())
        agentReason = QStringLiteral("Хост уже в режиме обслуживания");
    else if (support.isEmpty())
        agentReason = QStringLiteral("Нет сведений о хосте: обновите разметку");
    else if (!support.value(QStringLiteral("ok")).toBool())
        agentReason = str(support, "reason");
    else if (!m_ops.isEmpty())
        agentReason = QStringLiteral("Сначала примените или очистите очередь");
    set(AgentAction, !m_iid.isEmpty(), agentReason);
    // При ручной загрузке Recovery разметка по SSH ещё недоступна.
    const auto agent = m_agents.value(m_iid);
    const bool ready = recoveryReady();
    const bool idle = !running && !m_iid.isEmpty() && (m_ops.isEmpty() || waiting) && m_hosts->singleCheckedIid() == m_iid;
    // Возврат из Recovery в систему: если хост остался в Recovery (или его загрузили снова), к нему
    // можно подключиться заново, ядро прерывает ожидание системы.
    const bool leavingRecovery = str(agent, "state") == QLatin1String("leaving")
                                 && str(agent, "method") == QLatin1String("recovery");
    const bool rejoin = leavingRecovery && !m_iid.isEmpty() && m_hosts->singleCheckedIid() == m_iid
                        && (!running || m_runAction == QLatin1String("agent_leave"));
    if (m_recoveryOnly) {
        // Хост в системе: разметка по SSH, очередь - заданием; сеанс Recovery на связи - работа вживую.
        const bool editable = ready || (agent.isEmpty() && !m_iid.isEmpty());
        m_recoveryEntry->setVisible(agent.isEmpty() || waiting || leavingRecovery);
        m_refreshButton->setVisible(editable);
        m_toolbar->setVisible(editable);
        m_barScroll->setVisible(editable);
        m_table->setVisible(editable);
        m_tabs->setTabVisible(0, editable || !m_ops.isEmpty());
    }
    for (QAction *item : m_recoveryMenu->actions()) {
        if (item == m_logsAction)
            continue;
        if (!item->isSeparator()) {
            const auto command = item->data().toInt();
            item->setEnabled((idle && (command == recovery::Iso ? ready
                                      : agent.isEmpty()))
                             || (rejoin && command == recovery::Connect));
        }
    }
    set(UndoAction, true, m_ops.isEmpty() ? QStringLiteral("Очередь пуста") : QString());
    set(ClearAction, true, m_ops.isEmpty() ? QStringLiteral("Очередь пуста") : QString());
    const bool ok = m_preview.value(QStringLiteral("ok")).toBool(true);
    QString applyReason = m_ops.isEmpty() ? QStringLiteral("Очередь пуста")
                          : !ok           ? QStringLiteral("В очереди ошибка")
                                          : QString();
    if (applyReason.isEmpty() && recoverystate::jobActive(str(m_jobs.value(m_iid), "state")))
        applyReason = QStringLiteral("На хосте выполняется задание DNO Recovery");
    if (applyReason.isEmpty() && jobMode())
        applyReason = str(m_preview, "recovery_reason");
    set(ApplyAction, true, applyReason);
    action(ApplyAction)->setText(jobMode() ? QStringLiteral("Выполнить в Recovery") : QStringLiteral("Применить"));
    m_mode->setEnabled(!running && !m_recoveryOnly);
    // Журналы читаются с хоста в системе или из Recovery на связи (журналы заданий сервера - там же).
    m_logsAction->setEnabled(!m_iid.isEmpty() && m_hosts->singleCheckedIid() == m_iid
                             && (m_agents.value(m_iid).isEmpty() || recoveryReady()));
    action(RefreshAction)->setEnabled(!running && !waiting && !m_iid.isEmpty());
    m_hosts->setEnabled(!running);
    for (const auto &[button, members] : std::as_const(m_groups))
        button->setEnabled(std::any_of(members.begin(), members.end(), [](QAction *item) { return item->isEnabled(); }));
}

void PartitionEditorDialog::showMenu(const QPoint &globalPos)
{
    // Порядок и группы - как на панели.
    QMenu menu(this);
    const QList<QList<Action>> groups{{CreateAction, DeleteAction},
                                      {ResizeAction, FormatAction, RestoreAction, SaveImageAction, CheckAction},
                                      {LabelAction, NameAction, TypeAction, UuidAction, TableAction},
                                      {MountAction, UnmountAction, MoveAction}};
    for (const QList<Action> &ids : groups) {
        if (!menu.actions().isEmpty() && !menu.actions().constLast()->isSeparator())
            menu.addSeparator();
        for (Action id : ids) {
            if (action(id)->isEnabled())
                menu.addAction(action(id));
        }
    }
    if (!menu.actions().isEmpty() && menu.actions().constLast()->isSeparator())
        menu.removeAction(menu.actions().constLast());
    if (!menu.actions().isEmpty())
        menu.exec(globalPos);
}

// --- Очередь -----------------------------------------------------------------------------------

QString PartitionEditorDialog::nextId()
{
    return QStringLiteral("n%1").arg(m_nextId++);
}

void PartitionEditorDialog::addOperation(const QJsonObject &op)
{
    m_ops.append(op);
    m_tabs->setCurrentWidget(m_queue);
    rebuild();
    requestPreview();
}

void PartitionEditorDialog::undoOperation()
{
    if (m_ops.isEmpty() || isRunning())
        return;
    m_ops.removeLast();
    rebuild();
    requestPreview();
}

void PartitionEditorDialog::clearOperations()
{
    if (m_ops.isEmpty() || isRunning())
        return;
    m_ops = {};
    rebuild();
    requestPreview();
}

void PartitionEditorDialog::createPartition()
{
    const QJsonObject free = selectedFree();
    const QJsonObject disk = diskOf(m_selected);
    if (free.isEmpty())
        return;
    PartitionSizeDialog::Range range;
    range.low = range.start = num(free, "start");
    range.high = range.low + num(free, "size");
    range.size = range.high - range.low;
    range.maxSize = range.size;
    range.minSize = Mib;
    range.created = true;
    PartitionSizeDialog dialog(QStringLiteral("Новый раздел на %1").arg(str(disk, "path")), range, this);
    dialog.setObjectName(QStringLiteral("partitionSizeDialog"));
    const QJsonArray formats = m_preview.value(QStringLiteral("formats")).toArray();
    QComboBox *fs = fsCombo(formats, QStringLiteral("ext4"));
    auto *label = new QLineEdit;
    auto *name = new QLineEdit;
    name->setMaxLength(36);
    const QString table = str(disk, "table");
    QComboBox *type = typeCombo(m_preview.value(QStringLiteral("types")).toObject().value(table).toArray(), QString());
    dialog.extra()->addRow(QStringLiteral("Файловая система:"), fs);
    dialog.extra()->addRow(QStringLiteral("Метка ФС:"), label);
    if (table == QLatin1String("gpt"))
        dialog.extra()->addRow(QStringLiteral("Имя раздела:"), name);
    dialog.extra()->addRow(QStringLiteral("Тип раздела:"), type);
    connect(fs, &QComboBox::currentIndexChanged, &dialog, [fs, label] { label->setEnabled(!fs->currentData().toString().isEmpty()); });
    if (dialog.exec() != QDialog::Accepted)
        return;
    QJsonObject op{{QStringLiteral("op"), QStringLiteral("create")}, {QStringLiteral("id"), nextId()},
                   {QStringLiteral("disk"), str(disk, "path")}, {QStringLiteral("start"), qint64(dialog.start())},
                   {QStringLiteral("size"), qint64(dialog.size())}, {QStringLiteral("fstype"), fs->currentData().toString()}};
    if (label->isEnabled() && !label->text().trimmed().isEmpty())
        op.insert(QStringLiteral("label"), label->text().trimmed());
    if (table == QLatin1String("gpt") && !name->text().trimmed().isEmpty())
        op.insert(QStringLiteral("name"), name->text().trimmed());
    if (!type->currentData().toString().isEmpty())
        op.insert(QStringLiteral("type"), type->currentData().toString());
    m_selected = QStringLiteral("new:") + op.value(QStringLiteral("id")).toString();
    addOperation(op);
}

void PartitionEditorDialog::deletePartition()
{
    const QJsonObject part = selectedPartition();
    if (part.isEmpty())
        return;
    addOperation({{QStringLiteral("op"), QStringLiteral("delete")}, {QStringLiteral("part"), str(part, "key")}});
}

void PartitionEditorDialog::resizePartition()
{
    const QJsonObject part = selectedPartition();
    const QJsonObject info = part.value(QStringLiteral("actions")).toObject().value(QStringLiteral("resize_info")).toObject();
    if (part.isEmpty() || info.isEmpty())
        return;
    PartitionSizeDialog::Range range;
    range.low = num(info, "min_start");
    range.high = num(info, "max_end");
    range.start = num(part, "start");
    range.size = num(part, "size");
    range.minSize = num(info, "min_size");
    range.maxSize = num(info, "max_size");
    range.move = info.value(QStringLiteral("move")).toBool();
    range.fstype = str(part, "fstype");
    range.usedBytes = part.value(QStringLiteral("used")).toInteger(-1);
    range.created = part.value(QStringLiteral("new")).toBool();
    if (!range.move)
        range.high = std::min(range.high, range.start + std::max(range.maxSize, range.size));
    PartitionSizeDialog dialog(QStringLiteral("Размер и место %1").arg(str(part, "path")), range, this);
    dialog.setObjectName(QStringLiteral("partitionSizeDialog"));
    if (dialog.exec() != QDialog::Accepted)
        return;
    if (dialog.start() == range.start && dialog.size() == range.size)
        return;
    addOperation({{QStringLiteral("op"), QStringLiteral("resize")}, {QStringLiteral("part"), str(part, "key")},
                  {QStringLiteral("start"), qint64(dialog.start())}, {QStringLiteral("size"), qint64(dialog.size())}});
}

void PartitionEditorDialog::formatPartition()
{
    const QJsonObject part = selectedPartition();
    if (part.isEmpty())
        return;
    QDialog dialog(this);
    dialog.setWindowTitle(QStringLiteral("Форматировать %1").arg(str(part, "path")));
    auto *layout = new QVBoxLayout(&dialog);
    auto *form = new QFormLayout;
    QComboBox *fs = fsCombo(m_preview.value(QStringLiteral("formats")).toArray(), str(part, "fstype"));
    auto *label = new QLineEdit(str(part, "label"));
    form->addRow(QStringLiteral("Файловая система:"), fs);
    form->addRow(QStringLiteral("Метка ФС:"), label);
    layout->addLayout(form);
    auto *warning = new HintLabel(QStringLiteral("Все данные раздела будут удалены."));
    layout->addWidget(warning);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    layout->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    connect(fs, &QComboBox::currentIndexChanged, &dialog, [fs, label] { label->setEnabled(!fs->currentData().toString().isEmpty()); });
    if (dialog.exec() != QDialog::Accepted)
        return;
    QJsonObject op{{QStringLiteral("op"), QStringLiteral("format")}, {QStringLiteral("part"), str(part, "key")},
                   {QStringLiteral("fstype"), fs->currentData().toString()}};
    if (label->isEnabled() && !label->text().trimmed().isEmpty())
        op.insert(QStringLiteral("label"), label->text().trimmed());
    addOperation(op);
}

void PartitionEditorDialog::editLabel()
{
    const QJsonObject part = selectedPartition();
    if (part.isEmpty())
        return;
    bool ok = false;
    const QString text = QInputDialog::getText(this, QStringLiteral("Метка ФС %1").arg(str(part, "path")),
                                               QStringLiteral("Метка (пусто - убрать):"), QLineEdit::Normal,
                                               str(part, "label"), &ok);
    if (ok && text.trimmed() != str(part, "label"))
        addOperation({{QStringLiteral("op"), QStringLiteral("label")}, {QStringLiteral("part"), str(part, "key")},
                      {QStringLiteral("label"), text.trimmed()}});
}

void PartitionEditorDialog::editName()
{
    const QJsonObject part = selectedPartition();
    if (part.isEmpty())
        return;
    bool ok = false;
    const QString text = QInputDialog::getText(this, QStringLiteral("Имя раздела %1").arg(str(part, "path")),
                                               QStringLiteral("Имя в таблице GPT (пусто - убрать):"), QLineEdit::Normal,
                                               str(part, "name"), &ok);
    if (ok && text.trimmed() != str(part, "name"))
        addOperation({{QStringLiteral("op"), QStringLiteral("name")}, {QStringLiteral("part"), str(part, "key")},
                      {QStringLiteral("name"), text.trimmed().left(36)}});
}

void PartitionEditorDialog::editTypeFlags()
{
    const QJsonObject part = selectedPartition();
    const QJsonObject disk = diskOf(m_selected);
    if (part.isEmpty())
        return;
    const QString table = str(disk, "table");
    QDialog dialog(this);
    dialog.setWindowTitle(QStringLiteral("Тип и флаги %1").arg(str(part, "path")));
    auto *layout = new QVBoxLayout(&dialog);
    auto *form = new QFormLayout;
    auto *type = new QComboBox;
    for (const QJsonValue &value : m_preview.value(QStringLiteral("types")).toObject().value(table).toArray()) {
        const QJsonObject item = value.toObject();
        type->addItem(QStringLiteral("%1 (%2)").arg(str(item, "text"), str(item, "code")), str(item, "key"));
    }
    type->addItem(QStringLiteral("Другой…"), QStringLiteral("raw"));
    auto *raw = new QLineEdit;
    raw->setPlaceholderText(table == QLatin1String("gpt") ? QStringLiteral("GUID типа") : QStringLiteral("Код типа (две цифры)"));
    const QString currentKey = str(part, "type_key");
    int index = type->findData(currentKey);
    if (index < 0) {
        index = type->count() - 1;
        raw->setText(str(part, "type"));
    }
    type->setCurrentIndex(index);
    raw->setEnabled(type->currentData().toString() == QLatin1String("raw"));
    connect(type, &QComboBox::currentIndexChanged, &dialog,
            [type, raw] { raw->setEnabled(type->currentData().toString() == QLatin1String("raw")); });
    form->addRow(QStringLiteral("Тип раздела:"), type);
    form->addRow(QString(), raw);
    layout->addLayout(form);
    const QStringList current = part.value(QStringLiteral("flags")).toVariant().toStringList();
    QList<QCheckBox *> boxes;
    for (const QJsonValue &value : m_preview.value(QStringLiteral("flags")).toObject().value(table).toArray()) {
        const QJsonObject flag = value.toObject();
        auto *box = new QCheckBox(str(flag, "text"));
        box->setProperty("flagKey", str(flag, "key"));
        box->setChecked(current.contains(str(flag, "key")));
        layout->addWidget(box);
        boxes.append(box);
    }
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    layout->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    if (dialog.exec() != QDialog::Accepted)
        return;
    const QString key = type->currentData().toString();
    const QString value = key == QLatin1String("raw") ? QStringLiteral("raw:") + raw->text().trimmed() : key;
    const bool typeChanged = key == QLatin1String("raw") ? raw->text().trimmed().compare(str(part, "type"), Qt::CaseInsensitive) != 0
                                                         : key != currentKey;
    QStringList flags;
    for (QCheckBox *box : std::as_const(boxes)) {
        if (box->isChecked())
            flags.append(box->property("flagKey").toString());
    }
    QStringList before = current;
    before.sort();
    QStringList after = flags;
    after.sort();
    if (typeChanged)
        m_ops.append(QJsonObject{{QStringLiteral("op"), QStringLiteral("type")}, {QStringLiteral("part"), str(part, "key")},
                                 {QStringLiteral("type"), value}});
    if (before != after)
        m_ops.append(QJsonObject{{QStringLiteral("op"), QStringLiteral("flags")}, {QStringLiteral("part"), str(part, "key")},
                                 {QStringLiteral("flags"), QJsonArray::fromStringList(flags)}});
    if (typeChanged || before != after) {
        m_tabs->setCurrentWidget(m_queue);
        rebuild();
        requestPreview();
    }
}

void PartitionEditorDialog::newUuid()
{
    const QJsonObject part = selectedPartition();
    if (!part.isEmpty())
        addOperation({{QStringLiteral("op"), QStringLiteral("uuid")}, {QStringLiteral("part"), str(part, "key")}});
}

void PartitionEditorDialog::checkPartition()
{
    const QJsonObject part = selectedPartition();
    if (!part.isEmpty())
        addOperation({{QStringLiteral("op"), QStringLiteral("check")}, {QStringLiteral("part"), str(part, "key")}});
}

void PartitionEditorDialog::moveFolder()
{
    const QJsonObject part = selectedPartition();
    if (part.isEmpty())
        return;
    QDialog dialog(this);
    dialog.setWindowTitle(QStringLiteral("Перенести папку на %1").arg(str(part, "path")));
    auto *layout = new QVBoxLayout(&dialog);
    auto *form = new QFormLayout;
    auto *point = new QComboBox;
    point->setEditable(true);
    point->addItems({QStringLiteral("/home"), QStringLiteral("/var"), QStringLiteral("/srv"), QStringLiteral("/opt")});
    form->addRow(QStringLiteral("Папка системы:"), point);
    layout->addLayout(form);
    auto *remove = new QCheckBox(QStringLiteral("Удалить прежнюю папку после проверки копии"));
    layout->addWidget(remove);
    auto *hint = new HintLabel(QStringLiteral(
        "Файлы копируются на раздел с владельцами и правами, копия сверяется с папкой, в /etc/fstab появляется "
        "строка, которая подключает раздел в эту папку. Без отметки прежняя папка остаётся рядом "
        "(<папка>.dno-old): удалите её, когда проверите систему. Раздел должен быть пустым."));
    hint->setWordWrap(true);
    layout->addWidget(hint);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    layout->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    if (dialog.exec() != QDialog::Accepted || point->currentText().trimmed().isEmpty())
        return;
    addOperation({{QStringLiteral("op"), QStringLiteral("move")}, {QStringLiteral("part"), str(part, "key")},
                  {QStringLiteral("point"), point->currentText().trimmed()},
                  {QStringLiteral("remove_old"), remove->isChecked()}});
}

void PartitionEditorDialog::newTable()
{
    const QJsonObject disk = diskOf(m_selected);
    if (disk.isEmpty())
        return;
    const QStringList items{QStringLiteral("GPT (рекомендуется)"), QStringLiteral("MBR (старые компьютеры с BIOS)")};
    bool ok = false;
    const QString choice = QInputDialog::getItem(this, QStringLiteral("Новая таблица разделов"),
                                                 QStringLiteral("Таблица для %1. Все разделы диска и данные на них будут "
                                                                "удалены.").arg(str(disk, "path")),
                                                 items, 0, false, &ok);
    if (!ok)
        return;
    addOperation({{QStringLiteral("op"), QStringLiteral("table")}, {QStringLiteral("disk"), str(disk, "path")},
                  {QStringLiteral("label"), choice == items.first() ? QStringLiteral("gpt") : QStringLiteral("dos")}});
}

// --- Подключение -------------------------------------------------------------------------------

void PartitionEditorDialog::mountPartition()
{
    const QJsonObject part = selectedPartition();
    if (part.isEmpty())
        return;
    QString point;
    if (str(part, "fstype") != QLatin1String("swap") && str(part, "fstab_mount").isEmpty()) {
        bool ok = false;
        const QString suggested = QStringLiteral("/mnt/%1").arg(str(part, "label").isEmpty()
                                                                    ? str(part, "path").section(QLatin1Char('/'), -1)
                                                                    : str(part, "label"));
        point = QInputDialog::getText(this, QStringLiteral("Подключить %1").arg(str(part, "path")),
                                      QStringLiteral("Строки в /etc/fstab для раздела нет. Точка подключения (каталог "
                                                     "создаётся):"),
                                      QLineEdit::Normal, suggested, &ok).trimmed();
        if (!ok || point.isEmpty())
            return;
    }
    startMount(false, str(part, "path"), point);
}

void PartitionEditorDialog::unmountPartition()
{
    const QJsonObject part = selectedPartition();
    if (part.isEmpty())
        return;
    const bool swap = part.value(QStringLiteral("swap_active")).toBool();
    const QStringList users = part.value(QStringLiteral("users")).toVariant().toStringList();
    QString text = swap ? QStringLiteral("Выключить подкачку на %1?").arg(str(part, "path"))
                        : QStringLiteral("Отключить %1 (%2)?").arg(str(part, "path"),
                                                                    part.value(QStringLiteral("mountpoints")).toVariant().toStringList().join(QStringLiteral(", ")));
    if (!users.isEmpty())
        text += QStringLiteral("\nРаздел используют: %1.").arg(cloneNamesText(users));
    if (QMessageBox::question(this, windowTitleText, text, QMessageBox::Yes | QMessageBox::No, QMessageBox::No)
        == QMessageBox::Yes)
        startMount(true, str(part, "path"));
}

bool PartitionEditorDialog::startMount(bool unmount, const QString &device, const QString &point, bool force)
{
    if (m_iid.isEmpty() || isRunning() || device.isEmpty())
        return false;
    const QString runId = QUuid::createUuid().toString(QUuid::Id128);
    QJsonObject body{{QStringLiteral("run_id"), runId},
                     {QStringLiteral("action"), unmount ? QStringLiteral("unmount") : QStringLiteral("mount")},
                     {QStringLiteral("iid"), m_iid}, {QStringLiteral("device"), device}};
    if (!point.isEmpty())
        body.insert(QStringLiteral("point"), point);
    if (force)
        body.insert(QStringLiteral("force"), true);
    m_runBody = body;
    setRunning(runId, body.value(QStringLiteral("action")).toString());
    m_status->setText(unmount ? QStringLiteral("Отключение %1…").arg(device) : QStringLiteral("Подключение %1…").arg(device));
    appendLog(m_status->text());
    m_connection->request("POST", QStringLiteral("/partitions/runs"), body, {}, this, [this, runId](const ApiResult &result) {
        if (result.ok || runId != m_runId)
            return;
        m_status->setText(QStringLiteral("Не запущено: %1").arg(result.message));
        setRunning({}, {});
    });
    return true;
}

// --- Применение --------------------------------------------------------------------------------

void PartitionEditorDialog::applyQueue()
{
    if (m_ops.isEmpty() || isRunning())
        return;
    QStringList lines;
    QStringList warnings;
    const QJsonArray checked = m_preview.value(QStringLiteral("operations")).toArray();
    for (int index = 0; index < checked.size(); ++index) {
        const QJsonObject info = checked.at(index).toObject();
        lines.append(QStringLiteral("%1. %2").arg(index + 1).arg(str(info, "text")));
        warnings += info.value(QStringLiteral("warnings")).toVariant().toStringList();
    }
    warnings.removeDuplicates();
    const bool job = jobMode();
    QString text = job ? QStringLiteral("Выполнить на хосте %1 заданием DNO Recovery операции:\n\n%2")
                             .arg(m_names.value(m_iid, m_iid), lines.join(QLatin1Char('\n')))
                       : QStringLiteral("Выполнить на хосте %1 операции:\n\n%2").arg(m_names.value(m_iid, m_iid), lines.join(QLatin1Char('\n')));
    if (!warnings.isEmpty())
        text += QStringLiteral("\n\nВнимание:\n") + warnings.join(QLatin1Char('\n'));
    if (job && m_preview.value(QStringLiteral("recovery_install")).toBool())
        text += QStringLiteral("\n\nСначала на хост будет установлен (или обновлён) DNO Recovery из комплекта программы.");
    if (job)
        text += QStringLiteral("\n\nХост перезагрузится в DNO Recovery, выполнит задание сам, без связи с программой, и "
                               "вернётся в систему. При ошибке он останется в DNO Recovery и подключится к серверу. "
                               "Программы на хосте закроются, пользователи будут отключены.");
    text += QStringLiteral("\n\nОперации с разделами могут привести к потере данных. Сбой питания во время изменения "
                           "размера или перемещения портит раздел. Продолжить?");
    QMessageBox box(QMessageBox::Warning, windowTitleText, text, QMessageBox::Yes | QMessageBox::No, this);
    box.setDefaultButton(QMessageBox::No);
    box.button(QMessageBox::Yes)->setText(job ? QStringLiteral("Перезагрузить и выполнить") : QStringLiteral("Применить"));
    if (box.exec() != QMessageBox::Yes)
        return;
    if (job)
        startJob();
    else
        startApply();
}

bool PartitionEditorDialog::startApply()
{
    if (m_ops.isEmpty() || isRunning() || m_iid.isEmpty())
        return false;
    const QString runId = QUuid::createUuid().toString(QUuid::Id128);
    const QJsonObject body{{QStringLiteral("run_id"), runId}, {QStringLiteral("action"), QStringLiteral("apply")},
                           {QStringLiteral("iid"), m_iid}, {QStringLiteral("operations"), m_ops},
                           {QStringLiteral("fingerprint"), m_fingerprint}, {QStringLiteral("confirm"), true}};
    m_runBody = body;
    setRunning(runId, QStringLiteral("apply"));
    m_status->setText(QStringLiteral("Выполнение операций…"));
    m_tabs->setCurrentWidget(m_log);
    appendLog(QStringLiteral("Применение очереди: %1 операций").arg(m_ops.size()));
    m_connection->request("POST", QStringLiteral("/partitions/runs"), body, {}, this, [this, runId](const ApiResult &result) {
        if (result.ok || runId != m_runId)
            return;
        setRunning({}, {});
        m_status->setText(QStringLiteral("Не запущено: %1").arg(result.message));
        appendLog(m_status->text());
        if (result.code == QLatin1String("stale"))
            startInspect();
    });
    return true;
}

bool PartitionEditorDialog::startJob()
{
    if (m_ops.isEmpty() || isRunning() || m_iid.isEmpty())
        return false;
    const QString runId = QUuid::createUuid().toString(QUuid::Id128);
    const QJsonObject body{{QStringLiteral("run_id"), runId}, {QStringLiteral("action"), recovery::jobAction},
                           {QStringLiteral("iid"), m_iid}, {QStringLiteral("operations"), m_ops},
                           {QStringLiteral("fingerprint"), m_fingerprint}, {QStringLiteral("confirm"), true}};
    m_runBody = body;
    setRunning(runId, recovery::jobAction);
    m_status->setText(QStringLiteral("Передача задания хосту…"));
    m_tabs->setCurrentWidget(m_log);
    appendLog(QStringLiteral("Задание DNO Recovery: операций %1").arg(m_ops.size()));
    m_connection->request("POST", QStringLiteral("/partitions/runs"), body, {}, this, [this, runId](const ApiResult &result) {
        if (result.ok || runId != m_runId)
            return;
        setRunning({}, {});
        m_status->setText(QStringLiteral("Задание не передано: %1").arg(result.message));
        appendLog(m_status->text());
        if (result.code == QLatin1String("stale"))
            startInspect();
    });
    return true;
}

PartitionEditorDialog::RunMode PartitionEditorDialog::runMode() const
{
    return m_mode && m_mode->currentData().toString() == QLatin1String("recovery") ? RecoveryMode : SystemMode;
}

bool PartitionEditorDialog::jobMode() const
{
    if (m_recoveryOnly)
        return m_agents.value(m_iid).isEmpty();
    return runMode() == RecoveryMode;
}

void PartitionEditorDialog::setRunMode(RunMode mode)
{
    m_mode->setCurrentIndex(mode == RecoveryMode ? 1 : 0);
}

void PartitionEditorDialog::startRecoveryCheck()
{
    if (m_iid.isEmpty() || isRunning())
        return;
    m_recoveryChecked.append(m_iid);
    const QString command = recovery::commands.at(recovery::Status);
    const QString runId = QUuid::createUuid().toString(QUuid::Id128);
    m_runBody = {{QStringLiteral("silent"), true}};
    setRunning(runId, command);
    m_status->setText(QStringLiteral("Проверка DNO Recovery на хосте…"));
    m_connection->request("POST", recovery::route,
                          QJsonObject{{QStringLiteral("iid"), m_iid}, {QStringLiteral("action"), command},
                                      {QStringLiteral("run_id"), runId}, {QStringLiteral("confirm"), false}},
                          {}, this, [this, runId](const ApiResult &result) {
                              if (!result.ok && runId == m_runId) {
                                  setRunning({}, {});
                                  m_status->setText(QStringLiteral("DNO Recovery не проверен: %1").arg(result.message));
                              }
                          });
}

void PartitionEditorDialog::setRunning(const QString &runId, const QString &action)
{
    const bool was = isRunning();
    m_progress->setTextVisible(false);
    m_progress->setRange(0, 0);
    m_runId = runId;
    m_runAction = action;
    m_progress->setVisible(!runId.isEmpty());
    updateActions();
    updateAgentBar();
    if (was != isRunning())
        emit runningChanged(isRunning());
}

void PartitionEditorDialog::appendLog(const QString &text)
{
    m_log->appendPlainText(QStringLiteral("[%1] %2").arg(QTime::currentTime().toString(QStringLiteral("HH:mm:ss")), text));
}

EfiBootDialog *PartitionEditorDialog::openEfiBoot()
{
    if (m_iid.isEmpty() || isRunning())
        return nullptr;
    if (m_efiDialog) {
        m_efiDialog->raise();
        m_efiDialog->activateWindow();
        return m_efiDialog;
    }
    auto *dialog = new EfiBootDialog(m_connection, m_iid, m_names.value(m_iid, m_iid), this);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    m_efiDialog = dialog;
    dialog->open();
    dialog->startInspect();
    return dialog;
}

void PartitionEditorDialog::handleEvent(const QString &type, const QJsonObject &data)
{
    if (m_efiDialog)
        m_efiDialog->handleEvent(type, data);
    if (type == QLatin1String("partitions.agent")) {
        applyAgent(data);
        return;
    }
    if (type == QLatin1String("partitions.job")) {
        applyJob(data.value(QStringLiteral("job")).toObject(), data.value(QStringLiteral("lines")).toVariant().toStringList(),
                 data.value(QStringLiteral("replace")).toBool());
        return;
    }
    if (m_runId.isEmpty() || str(data, "client_id") != m_connection->clientId() || str(data, "run_id") != m_runId)
        return;
    if (type == QLatin1String("partitions.state")) {
        const QString phase = str(data, "phase");
        if (!phase.isEmpty() && str(data, "state") != QLatin1String("failed")) {
            if (m_runAction == recovery::commands.at(recovery::Iso)) {
                const int percent = data.value(recovery::isoPercent).toInt(-1);
                const bool measured = percent >= 0 && percent <= 100;
                m_progress->setTextVisible(measured);
                m_progress->setRange(0, measured ? 100 : 0);
                if (measured) {
                    m_progress->setValue(percent);
                    const double total = data.value(QStringLiteral("total")).toDouble();
                    m_status->setText(total > 0 ? QStringLiteral("%1 (%2 из %3 МиБ)")
                                                      .arg(phase)
                                                      .arg(data.value(QStringLiteral("done")).toDouble() / 1048576, 0, 'f', 1)
                                                      .arg(total / 1048576, 0, 'f', 1)
                                                : phase);
                    return;
                }
            }
            m_status->setText(phase + QStringLiteral("…"));
            // Подключение уже попадает в журнал через partitions.agent.
            const bool joining = m_runAction == recovery::commands.at(recovery::Connect);
            const auto state = str(data, "state");
            if (joining && (state == QLatin1String("connecting") || state == QLatin1String("rebooting")))
                return;
            if (m_runAction == QLatin1String("apply") || m_runAction.startsWith(QLatin1String("recovery_")))
                appendLog(phase);
        }
    } else if (type == QLatin1String("partitions.step")) {
        const int index = data.value(QStringLiteral("index")).toInt();
        const QString state = str(data, "state");
        if (QListWidgetItem *item = m_queue->item(index)) {
            item->setIcon(icons::icon(state == QLatin1String("done")     ? QStringLiteral("result_success")
                                      : state == QLatin1String("failed") ? QStringLiteral("result_failure")
                                                                         : QStringLiteral("result_executing")));
            m_queue->scrollToItem(item);
        }
        if (state == QLatin1String("running"))
            appendLog(QStringLiteral("%1. %2").arg(index + 1).arg(str(data, "text")));
        else if (state == QLatin1String("failed"))
            appendLog(QStringLiteral("Ошибка операции %1: %2").arg(index + 1).arg(str(data, "text")));
    } else if (type == QLatin1String("partitions.inspect")) {
        if (str(data, "iid") == m_iid && (!m_recoveryOnly || recoveryReady() || m_agents.value(m_iid).isEmpty()))
            applyInspect(m_iid, data.value(QStringLiteral("inspect")).toObject(), str(data, "fingerprint"));
    } else if (type == QLatin1String("partitions.finished")) {
        onFinished(data);
    } else if (type == QLatin1String("clone.hosts")) {
        // Восстановление из образа: строка цели (этот хост) - этап, ход и ошибка.
        for (const QJsonValue &value : data.value(QStringLiteral("items")).toArray()) {
            const QJsonObject item = value.toObject();
            if (str(item, "iid") != m_iid)
                continue;
            if (!str(item, "phase").isEmpty())
                m_restorePhase = str(item, "phase");
            const QJsonValue percent = item.value(QStringLiteral("percent"));
            if (percent.isDouble())
                m_progress->setValue(int(percent.toDouble()));
            if (!str(item, "error").isEmpty())
                m_restoreError = str(item, "error");
            if (!m_restorePhase.isEmpty()) {
                m_status->setText(percent.isDouble() ? QStringLiteral("%1… %2%").arg(m_restorePhase).arg(int(percent.toDouble()))
                                                     : m_restorePhase + QStringLiteral("…"));
            }
        }
    } else if (type == QLatin1String("clone.log")) {
        for (const QJsonValue &value : data.value(QStringLiteral("entries")).toArray()) {
            const QJsonObject entry = value.toObject();
            appendLog(str(entry, "iid") == m_iid || str(entry, "host").isEmpty()
                          ? str(entry, "message")
                          : QStringLiteral("%1: %2").arg(str(entry, "host"), str(entry, "message")));
        }
    } else if (type == QLatin1String("clone.finished")) {
        restoreFinished(data);
    }
}

// --- Восстановление из образа -----------------------------------------------------------------

void PartitionEditorDialog::restoreImage()
{
    if (m_iid.isEmpty() || isRunning())
        return;
    const QJsonObject part = selectedPartition();
    const QJsonObject free = selectedFree();
    const QJsonObject disk = diskOf(m_selected);
    const bool wholeDisk = m_selected.startsWith(QLatin1String("disk:")) && !disk.isEmpty();
    if (part.isEmpty() && free.isEmpty() && !wholeDisk)
        return;
    RestoreImageDialog::Target target;
    target.iid = m_iid;
    target.host = m_names.value(m_iid, m_iid);
    target.disk = str(disk, "path");
    target.inspect = m_inspect;
    if (wholeDisk) {
        target.wholeDisk = true;
        target.size = num(disk, "size");
        target.text = QStringLiteral("диск %1 (%2)").arg(target.disk, sizeText(target.size));
    } else if (!part.isEmpty()) {
        target.device = str(part, "path");
        target.start = num(part, "start");
        target.size = num(part, "size");
        target.fstype = str(part, "fstype");
        target.label = str(part, "label");
        target.mount = str(part, "fstab_mount");
        target.text = QStringLiteral("раздел %1 (%2, %3)").arg(target.device, fsTitle(target.fstype), sizeText(target.size));
    } else {
        target.start = num(free, "start");
        target.size = num(free, "size");
        target.text = QStringLiteral("свободное место на %1 с %2, %3").arg(target.disk, sizeText(target.start), sizeText(target.size));
    }
    QString dir = m_settings->value(QStringLiteral("image_dir")).toString();
    if (dir.isEmpty()) {
        // Папка, где образы открывал или сохранял мастер клонирования.
        QSettings clone(ViewState::fileName(), configfile::settingsFormat());
        dir = clone.value(QStringLiteral("clone/image_dir"), m_storeDir).toString();
    }
    RestoreImageDialog dialog(m_connection, target, dir, this);
    // Выбор файла образа - сразу при открытии окна.
    QTimer::singleShot(0, &dialog, [&dialog] { dialog.openImage(); });
    const bool accepted = dialog.exec() == QDialog::Accepted;
    if (!dialog.imageDir().isEmpty())
        m_settings->setValue(QStringLiteral("image_dir"), dialog.imageDir());
    if (accepted && dialog.viaRecovery())
        startRestoreJob(dialog.recoveryRestore());
    else if (accepted)
        startRestore(dialog.runBody());
}

bool PartitionEditorDialog::startRestoreJob(const QJsonObject &restore)
{
    if (m_iid.isEmpty() || isRunning() || restore.isEmpty())
        return false;
    const QString runId = QUuid::createUuid().toString(QUuid::Id128);
    const QJsonObject body{{QStringLiteral("run_id"), runId}, {QStringLiteral("action"), recovery::jobAction},
                           {QStringLiteral("iid"), m_iid}, {QStringLiteral("restore"), restore},
                           {QStringLiteral("fingerprint"), m_fingerprint}, {QStringLiteral("confirm"), true}};
    m_runBody = body;
    // Экран консоли DNO Recovery откроется, когда Recovery задания подключится к серверу.
    m_consoleForJob = m_iid;
    setRunning(runId, recovery::jobAction);
    m_status->setText(QStringLiteral("Передача задания хосту…"));
    m_tabs->setCurrentWidget(m_log);
    appendLog(QStringLiteral("Задание DNO Recovery: восстановление диска из образа"));
    m_connection->request("POST", QStringLiteral("/partitions/runs"), body, {}, this, [this, runId](const ApiResult &result) {
        if (result.ok || runId != m_runId)
            return;
        m_consoleForJob.clear();
        setRunning({}, {});
        m_status->setText(QStringLiteral("Задание не передано: %1").arg(result.message));
        appendLog(m_status->text());
        if (result.code == QLatin1String("stale"))
            startInspect();
    });
    return true;
}

bool PartitionEditorDialog::startRestore(const QJsonObject &body)
{
    if (m_iid.isEmpty() || isRunning() || body.isEmpty())
        return false;
    const QString runId = QUuid::createUuid().toString(QUuid::Id128);
    QJsonObject request = body;
    request.insert(QStringLiteral("run_id"), runId);
    if (recoveryReady())
        request.insert(recovery::imageMode, true);
    m_runBody = request;
    m_restoreError.clear();
    m_restorePhase.clear();
    setRunning(runId, QStringLiteral("restore"));
    m_progress->setRange(0, 100);
    m_progress->setValue(0);
    m_status->setText(QStringLiteral("Восстановление из образа…"));
    m_tabs->setCurrentWidget(m_log);
    appendLog(m_status->text());
    m_connection->request("POST", QStringLiteral("/clone/runs"), request, {}, this, [this, runId](const ApiResult &result) {
        if (result.ok || runId != m_runId)
            return;
        setRunning({}, {});
        m_status->setText(QStringLiteral("Не запущено: %1").arg(result.message));
        appendLog(m_status->text());
        if (result.code == QLatin1String("stale"))
            startInspect();
    });
    return true;
}

QString PartitionEditorDialog::suggestedImageName(const QJsonObject &part) const
{
    QString mount = str(part, "fstab_mount");
    const QJsonArray points = part.value(QStringLiteral("mountpoints")).toArray();
    if (!points.isEmpty())
        mount = points.first().toString();
    return cloneImageFileName(m_names.value(m_iid, m_iid),
                              {{str(part, "path"), str(part, "fstype"), str(part, "label"), mount}},
                              QDateTime::currentDateTime());
}

QString PartitionEditorDialog::suggestedDiskImageName(const QJsonObject &disk) const
{
    return cloneImageFileName(m_names.value(m_iid, m_iid), {{str(disk, "path"), QString(), QStringLiteral("disk"), QString()}},
                              QDateTime::currentDateTime());
}

void PartitionEditorDialog::saveImage()
{
    if (m_iid.isEmpty() || isRunning())
        return;
    const QJsonObject part = selectedPartition();
    const QJsonObject disk = diskOf(m_selected);
    const bool wholeDisk = m_selected.startsWith(QLatin1String("disk:")) && !disk.isEmpty();
    if (part.isEmpty() && !wholeDisk)
        return;
    QString dir = m_settings->value(QStringLiteral("image_dir")).toString();
    if (dir.isEmpty()) {
        QSettings clone(ViewState::fileName(), configfile::settingsFormat());
        dir = clone.value(QStringLiteral("clone/save_parent"), clone.value(QStringLiteral("clone/image_dir"))).toString();
    }
    if (dir.isEmpty())
        dir = m_storeDir.isEmpty() ? QDir::homePath() : m_storeDir;
    // Хранилище создаётся при первом сохранении: окно выбора файла открывается в нём.
    if (dir == m_storeDir)
        QDir().mkpath(dir);
    const QString what = wholeDisk ? QStringLiteral("диск %1 целиком").arg(str(disk, "path")) : str(part, "path");
    QString file = QFileDialog::getSaveFileName(this, QStringLiteral("Сохранить %1 в образ").arg(what),
                                                QDir(dir).filePath((wholeDisk ? suggestedDiskImageName(disk) : suggestedImageName(part))),
                                                CloneWizardDialog::imageFileFilter());
    if (file.isEmpty())
        return;
    if (QFileInfo(file).suffix().isEmpty())
        file += QStringLiteral(".dnoimg");
    file = QDir::toNativeSeparators(file);
    m_settings->setValue(QStringLiteral("image_dir"), QFileInfo(file).absolutePath());
    startSaveImage(wholeDisk ? m_selected : str(part, "key"), file);
}

bool PartitionEditorDialog::startSaveImage(const QString &key, const QString &path)
{
    if (m_iid.isEmpty() || isRunning() || key.isEmpty() || path.isEmpty())
        return false;
    const QString runId = QUuid::createUuid().toString(QUuid::Id128);
    QJsonObject request{{QStringLiteral("run_id"), runId},
                              {QStringLiteral("action"), QStringLiteral("save_image")},
                              {QStringLiteral("source"), m_iid},
                              {QStringLiteral("image"), QJsonObject{{QStringLiteral("path"), path}}},
                              {QStringLiteral("options"), QJsonObject{{QStringLiteral("compression"), QStringLiteral("auto")}}}};
    // Ключ "disk:<путь>" - диск целиком: все его разделы, описание образа хранит и разделы без данных.
    const bool wholeDisk = key.startsWith(QLatin1String("disk:"));
    if (wholeDisk)
        request.insert(QStringLiteral("disk"), key.mid(5));
    else
        request.insert(QStringLiteral("partitions"), QJsonArray{QJsonObject{{QStringLiteral("key"), key}}});
    if (recoveryReady())
        request.insert(recovery::imageMode, true);
    m_runBody = request;
    m_restoreError.clear();
    m_restorePhase.clear();
    setRunning(runId, QStringLiteral("save"));
    m_progress->setRange(0, 100);
    m_progress->setValue(0);
    m_status->setText(QStringLiteral("Сохранение %1 в образ…").arg(wholeDisk ? QStringLiteral("диска ") + key.mid(5) : key));
    m_tabs->setCurrentWidget(m_log);
    appendLog(QStringLiteral("Сохранение %1 в образ %2").arg(key, path));
    m_connection->request("POST", QStringLiteral("/clone/runs"), request, {}, this, [this, runId](const ApiResult &result) {
        if (result.ok || runId != m_runId)
            return;
        setRunning({}, {});
        m_status->setText(QStringLiteral("Не запущено: %1").arg(result.message));
        appendLog(m_status->text());
        if (result.code == QLatin1String("stale"))
            startInspect();
    });
    return true;
}

void PartitionEditorDialog::restoreFinished(const QJsonObject &data)
{
    if (m_runAction == QLatin1String("save")) {
        const bool aborted = data.value(QStringLiteral("aborted")).toBool();
        const bool ok = !aborted && data.value(QStringLiteral("ok")).toInt() > 0 && data.value(QStringLiteral("failed")).toInt() == 0;
        const QString path = m_runBody.value(QStringLiteral("image")).toObject().value(QStringLiteral("path")).toString();
        setRunning({}, {});
        const QString error = !m_restoreError.isEmpty() ? m_restoreError
                              : aborted                 ? QStringLiteral("прервано")
                                                        : QStringLiteral("образ не сохранён");
        m_status->setText(ok ? QStringLiteral("Образ сохранён: %1").arg(path) : QStringLiteral("Сохранение не удалось: %1").arg(error));
        appendLog(m_status->text());
        if (!ok)
            QMessageBox::warning(this, windowTitleText, m_status->text());
        return;
    }
    if (m_runAction != QLatin1String("restore"))
        return;
    const bool aborted = data.value(QStringLiteral("aborted")).toBool();
    const bool ok = !aborted && data.value(QStringLiteral("ok")).toInt() > 0 && data.value(QStringLiteral("failed")).toInt() == 0;
    setRunning({}, {});
    const QString error = !m_restoreError.isEmpty() ? m_restoreError
                          : aborted                 ? QStringLiteral("прервано")
                                                    : QStringLiteral("раздел не восстановлен");
    const bool whole = m_runBody.contains(QStringLiteral("disk"));
    m_status->setText(ok ? (whole ? QStringLiteral("Диск восстановлен из образа") : QStringLiteral("Раздел восстановлен из образа"))
                         : QStringLiteral("Восстановление не удалось: %1").arg(error));
    appendLog(m_status->text());
    // Разметка после восстановления (и после сбоя: прежний раздел мог вернуться из резервной копии).
    startInspect();
    if (!ok)
        QMessageBox::warning(this, windowTitleText, m_status->text());
}

void PartitionEditorDialog::onFinished(const QJsonObject &data)
{
    const QString action = m_runAction;
    const QJsonObject body = m_runBody;
    const bool ok = data.value(QStringLiteral("ok")).toBool();
    const QString error = str(data, "error");
    const QStringList notes = data.value(QStringLiteral("notes")).toVariant().toStringList();
    setRunning({}, {});
    for (const QString &note : notes)
        appendLog(note);
    if (action == QLatin1String("inspect")) {
        m_status->setText(ok ? QStringLiteral("Разметка прочитана") : QStringLiteral("Анализ не удался: %1").arg(error));
        if (!ok)
            appendLog(m_status->text());
        rebuild();
        return;
    }
    if (action == recovery::jobAction) {
        if (ok) {
            m_status->setText(QStringLiteral("Задание передано: хост перезагружается в DNO Recovery"));
            m_ops = {};
        } else {
            m_status->setText(QStringLiteral("Задание не передано: %1").arg(error));
            appendLog(m_status->text());
            if (!data.value(QStringLiteral("stale")).toBool())
                QMessageBox::warning(this, windowTitleText, error);
        }
        requestPreview();
        rebuild();
        return;
    }
    if (action == recovery::commands.at(recovery::Status) && body.value(QStringLiteral("silent")).toBool()) {
        // Проверка перед заданием: итог - в причине недоступности задания (preview).
        if (!ok)
            appendLog(QStringLiteral("DNO Recovery не проверен: %1").arg(error));
        requestPreview();
        rebuild();
        return;
    }
    if (action.startsWith(QStringLiteral("recovery_"))) {
        if (action == recovery::commands.at(recovery::Status))
            requestPreview();
        m_status->setText(ok ? QStringLiteral("DNO Recovery: готово") : error);
        const auto vnc = data.value(QStringLiteral("vnc")).toObject();
        if (ok && str(vnc, "source") == QLatin1String("recovery"))
            openRecoveryScreen();
        if (!ok) {
            appendLog(error);
            if (action != recovery::commands.at(recovery::Connect))
                QMessageBox::warning(this, windowTitleText, error);
        }
        rebuild();
        return;
    }
    if (action == QLatin1String("agent_enter") || action == QLatin1String("agent_leave")) {
        const bool enter = action == QLatin1String("agent_enter");
        m_status->setText(ok ? (enter ? QStringLiteral("Хост в режиме обслуживания: диски не подключены")
                                      : QStringLiteral("Хост вернулся в систему"))
                             : QStringLiteral("Ошибка: %1").arg(error));
        appendLog(m_status->text());
        rebuild();
        if (!ok)
            QMessageBox::warning(this, windowTitleText, error);
        return;
    }
    if (action == QLatin1String("apply")) {
        if (ok) {
            m_status->setText(QStringLiteral("Операции выполнены"));
            appendLog(m_status->text());
            m_ops = {};
        } else if (data.value(QStringLiteral("stale")).toBool()) {
            // Разметка изменилась до начала: ничего не выполнено, очередь остаётся для проверки.
            m_status->setText(error);
            appendLog(error);
        } else {
            const int done = data.value(QStringLiteral("done")).toArray().size();
            m_status->setText(QStringLiteral("Ошибка: %1").arg(error));
            appendLog(QStringLiteral("Выполнено операций: %1 из %2. %3").arg(done).arg(m_ops.size()).arg(error));
            // Выполненная часть уже на хосте: очередь опиралась на прежнюю разметку и очищается.
            m_ops = {};
            QMessageBox::warning(this, windowTitleText,
                                 QStringLiteral("Выполнено операций: %1. Ошибка: %2\n\nОчередь очищена: проверьте разметку "
                                                "и добавьте операции заново.").arg(done).arg(error));
        }
        requestPreview();
        rebuild();
        return;
    }
    // Подключение и отключение.
    if (ok) {
        m_status->setText(action == QLatin1String("unmount") ? QStringLiteral("Раздел отключён") : QStringLiteral("Раздел подключён"));
        appendLog(m_status->text());
        return;
    }
    m_status->setText(QStringLiteral("Ошибка: %1").arg(error));
    appendLog(m_status->text());
    if (action == QLatin1String("unmount") && !body.value(QStringLiteral("force")).toBool()) {
        const auto answer = QMessageBox::question(
            this, windowTitleText,
            QStringLiteral("%1\n\nЗавершить сеансы пользователей и программы, которые держат раздел, и отключить его?").arg(error),
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
        if (answer == QMessageBox::Yes)
            startMount(true, str(body, "device"), {}, true);
    } else {
        QMessageBox::warning(this, windowTitleText, error);
    }
}

// --- Режим обслуживания -----------------------------------------------------------------------

void PartitionEditorDialog::applyAgent(const QJsonObject &data)
{
    const QString iid = str(data, "iid");
    if (iid.isEmpty())
        return;
    const QString state = str(data, "state");
    if (state == QLatin1String("off") || state == QLatin1String("failed")) {
        const bool afterJob = str(m_agents.value(iid), "boot") == QLatin1String("job");
        m_agents.remove(iid);
        if (iid == m_iid) {
            if (m_recoveryOnly) {
                ++m_previewSeq;
                m_inspect = {};
                m_preview = {};
                m_fingerprint.clear();
                m_ops = {};
                m_tabs->setCurrentWidget(m_log);
                m_status->setText(QStringLiteral("Сеанс Recovery завершён"));
                rebuild();
            }
            const QString text = !str(data, "error").isEmpty() ? QStringLiteral("Режим обслуживания: %1").arg(str(data, "error"))
                                                                : str(data, "note");
            // Для своего запуска причину отказа покажет partitions.finished.
            const bool ownEntry = m_runAction == recovery::commands.at(recovery::Connect)
                               || m_runAction == QLatin1String("agent_enter");
            if (!text.isEmpty() && !(ownEntry && state == QLatin1String("failed")))
                appendLog(text);
            // Хост вернулся в систему после задания DNO Recovery: разметка читается заново.
            // В окне Recovery хост, вернувшийся в систему, снова читается по SSH.
            if ((afterJob || m_recoveryOnly) && state == QLatin1String("off") && m_ops.isEmpty() && !isRunning()
                && m_hosts->singleCheckedIid() == iid)
                startInspect();
        }
    } else {
        const auto previous = m_agents.value(iid);
        const QString before = str(previous, "phase");
        m_agents.insert(iid, data);
        if (iid == m_iid && str(previous, "state") == recovery::waiting && state == QLatin1String("preparing")) {
            ++m_previewSeq;
            m_ops = {};
            m_preview = {};
            m_inspect = {};
            m_fingerprint.clear();
            rebuild();
        }
        if (iid == m_iid && !str(data, "phase").isEmpty() && str(data, "phase") != before)
            appendLog(str(data, "phase"));
        // Задание восстановления из образа: экран консоли Recovery - как только Recovery на связи.
        if (iid == m_consoleForJob && state == QLatin1String("ready") && str(data, "boot") == QLatin1String("job")
            && data.value(QStringLiteral("console_screen")).toBool()) {
            m_consoleForJob.clear();
            if (iid == m_iid)
                openRecoveryConsole();
        }
        // Если окно открыли во время восстановления связи, первый анализ мог ещё не запуститься.
        if (iid == m_iid && !isRunning() && m_ops.isEmpty() && (m_preview.isEmpty() || str(previous, "state") == recovery::waiting)
            && str(data, "method") == QLatin1String("recovery") && state == QLatin1String("ready")
            && (str(previous, "state") == QLatin1String("rebooting") || str(previous, "state") == recovery::waiting
                || (m_recoveryOnly && previous.isEmpty())))
            startInspect();
    }
    updateAgentBar();
    updateActions();
}

void PartitionEditorDialog::updateAgentBar()
{
    if (!m_agentBar)
        return;
    const QJsonObject agent = m_agents.value(m_iid);
    const QJsonObject job = m_jobs.value(m_iid);
    const QString jobState = str(job, "state");
    // Плашка: хост в Recovery или режиме обслуживания, идущее задание или итог задания, ещё не просмотренный.
    const bool jobShown = recoverystate::jobActive(jobState)
                          || (recoverystate::jobProblem(jobState) && !job.value(QStringLiteral("acknowledged")).toBool());
    m_agentBar->setVisible(!agent.isEmpty() || jobShown);
    m_agentLeave->setVisible(!agent.isEmpty());
    m_agentConsole->setVisible(str(agent, "method") == QLatin1String("recovery")
                               && agent.value(QStringLiteral("console_screen")).toBool());
    m_agentConsole->setEnabled(str(agent, "state") == QLatin1String("ready"));
    if (agent.isEmpty()) {
        m_agentText->setText(jobShown ? recoverystate::stateText({}, job) : QString());
        return;
    }
    const QString state = str(agent, "state");
    const bool recoveryMethod = str(agent, "method") == QLatin1String("recovery");
    QString text;
    if (state == QLatin1String("ready") && recoveryMethod) {
        text = recoverystate::stateText(agent, job);
        if (!str(agent, "address").isEmpty())
            text += QStringLiteral(". Адрес %1").arg(str(agent, "address"));
        if (!str(agent, "phase").isEmpty() && str(agent, "boot") != QLatin1String("job"))
            text += QStringLiteral(". ") + str(agent, "phase");
    } else if (state == QLatin1String("ready")) {
        const QDateTime since = QDateTime::fromSecsSinceEpoch(qint64(agent.value(QStringLiteral("since")).toDouble()));
        text = QStringLiteral("Хост в режиме обслуживания с %1: работает из памяти, диски не подключены. "
                              "Без связи с ядром он сам вернётся в систему через 30 минут.")
                   .arg(since.toString(QStringLiteral("HH:mm")));
    } else if (state == recovery::waiting) {
        text = QStringLiteral("Связь с Recovery потеряна. Recovery подключается к ядру сам: дождитесь "
                              "восстановления связи.");
        if (recoverystate::jobActive(str(agent.value(QStringLiteral("job")).toObject(), "state")))
            text += QStringLiteral(" Задание выполняется на хосте и без связи.");
    } else if (state == QLatin1String("leaving") && recoveryMethod) {
        text = QStringLiteral("Хост возвращается в систему… Если он остался в DNO Recovery или загружен в него снова, "
                              "подключитесь заново: «Подключиться по IP».");
    } else if (state == QLatin1String("leaving")) {
        text = QStringLiteral("Хост возвращается в систему…");
    } else if (str(agent, "boot") == QLatin1String("job")) {
        text = recoverystate::stateText(agent, job);
    } else {
        text = QStringLiteral("Переход в режим обслуживания: %1…").arg(str(agent, "phase"));
    }
    m_agentText->setText(text);
    // Пока Recovery выполняет задание, вернуть хост нельзя: задание вернёт его само.
    const bool jobRunning = str(agent, "boot") == QLatin1String("job")
                            && recoverystate::jobActive(str(agent.value(QStringLiteral("job")).toObject(), "state"));
    m_agentLeave->setEnabled(state == QLatin1String("ready") && !isRunning() && !jobRunning);
    m_agentLeave->setToolTip(jobRunning ? QStringLiteral("Recovery выполняет задание и вернёт хост в систему сам")
                                        : QString());
}

// --- Задания DNO Recovery ----------------------------------------------------------------------

void PartitionEditorDialog::loadJobs()
{
    const QString iid = m_iid;
    if (iid.isEmpty())
        return;
    m_connection->request("GET", QStringLiteral("/partitions/jobs"), QJsonValue(),
                          {{QStringLiteral("iid"), iid}, {QStringLiteral("active"), QStringLiteral("1")}}, this,
                          [this, iid](const ApiResult &result) {
                              if (!result.ok || iid != m_iid)
                                  return;
                              const QJsonArray items = result.object().value(QStringLiteral("items")).toArray();
                              if (items.isEmpty())
                                  return;
                              const QJsonObject job = items.first().toObject();
                              m_jobs.insert(iid, job);
                              const QString id = str(job, "id");
                              // Журнал задания с начала: окно открыто во время задания или после него.
                              m_connection->request(
                                  "GET", QStringLiteral("/partitions/jobs/%1/log").arg(id), QJsonValue(), {}, this,
                                  [this, iid, job](const ApiResult &log) {
                                      if (iid != m_iid)
                                          return;
                                      appendLog(QStringLiteral("Задание DNO Recovery от %1: %2")
                                                    .arg(QDateTime::fromSecsSinceEpoch(qint64(job.value(QStringLiteral("created")).toDouble()))
                                                             .toString(QStringLiteral("dd.MM HH:mm")),
                                                         recoverystate::jobStateText(str(job, "state"))));
                                      if (log.ok) {
                                          for (const QJsonValue &line : log.object().value(QStringLiteral("lines")).toArray())
                                              appendLog(QStringLiteral("Recovery: ") + str(line.toObject(), "text"));
                                      }
                                      if (!str(job, "error").isEmpty())
                                          appendLog(QStringLiteral("Ошибка задания: ") + str(job, "error"));
                                      if (!recoverystate::jobActive(str(job, "state")))
                                          acknowledgeJob(job);
                                  });
                              updateAgentBar();
                              updateActions();
                          });
}

void PartitionEditorDialog::applyJob(const QJsonObject &job, const QStringList &lines, bool replaced)
{
    const QString iid = str(job, "iid");
    const QString id = str(job, "id");
    if (iid.isEmpty() || id.isEmpty())
        return;
    const QJsonObject previous = m_jobs.value(iid);
    if (!previous.isEmpty() && str(previous, "id") != id
        && job.value(QStringLiteral("created")).toDouble() < previous.value(QStringLiteral("created")).toDouble())
        return;
    m_jobs.insert(iid, job);
    if (iid == m_iid) {
        // Журнал целиком с раздела EFI (после возврата хоста) повторил бы строки, пришедшие по ходу.
        if (replaced)
            appendLog(QStringLiteral("Журнал задания прочитан с хоста: «DNO Recovery > Журналы DNO Recovery на хосте…»"));
        else
            for (const QString &line : lines)
                appendLog(QStringLiteral("Recovery: ") + line);
        const QString state = str(job, "state");
        if (state != str(previous, "state") || str(previous, "id") != id) {
            QString text = QStringLiteral("Задание DNO Recovery: %1").arg(recoverystate::jobStateText(state));
            if (!str(job, "error").isEmpty())
                text += QStringLiteral(": ") + str(job, "error");
            appendLog(text);
            if (!isRunning())
                m_status->setText(text);
            if (!recoverystate::jobActive(state)) {
                if (isVisible())
                    acknowledgeJob(job);
                // Хост в системе: разметка после задания.
                if (state != QLatin1String("failed") && m_agents.value(iid).isEmpty() && m_ops.isEmpty() && !isRunning())
                    startInspect();
            }
        }
    }
    updateAgentBar();
    updateActions();
}

void PartitionEditorDialog::acknowledgeJob(const QJsonObject &job)
{
    if (job.value(QStringLiteral("acknowledged")).toBool() || recoverystate::jobActive(str(job, "state")))
        return;
    m_connection->request("POST", QStringLiteral("/partitions/jobs/%1/ack").arg(str(job, "id")), QJsonObject(), {}, this,
                          [](const ApiResult &) {});
}

QDialog *PartitionEditorDialog::openRecoveryLogs()
{
    if (m_iid.isEmpty())
        return nullptr;
    const QString iid = m_iid;
    auto *dialog = new QDialog(this);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setWindowTitle(QStringLiteral("Журналы DNO Recovery - %1").arg(m_names.value(iid, iid)));
    dialog->setObjectName(QStringLiteral("recoveryLogs"));
    dialog->resize(980, 600);
    auto *layout = new QVBoxLayout(dialog);
    auto *hint = new HintLabel(QStringLiteral(
        "Задания - журналы, которые хранит сервер. Сеансы - журналы DNO Recovery на разделе EFI хоста: их пишет каждый "
        "запуск Recovery (вручную, оператором, заданием); читаются по SSH из системы или по связи с Recovery."));
    hint->setWordWrap(true);
    layout->addWidget(hint);
    auto *split = new QSplitter(Qt::Horizontal);
    auto *list = new QListWidget;
    list->setObjectName(QStringLiteral("logList"));
    auto *text = new QPlainTextEdit;
    text->setObjectName(QStringLiteral("logText"));
    text->setReadOnly(true);
    text->setLineWrapMode(QPlainTextEdit::NoWrap);
    text->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    split->addWidget(list);
    split->addWidget(text);
    split->setStretchFactor(1, 1);
    split->setSizes({300, 680});
    layout->addWidget(split, 1);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close);
    auto *refresh = buttons->addButton(QStringLiteral("Обновить"), QDialogButtonBox::ActionRole);
    layout->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::rejected, dialog, &QDialog::close);
    constexpr int JobRole = Qt::UserRole + 1;
    constexpr int FileRole = Qt::UserRole + 2;
    // Номер заполнения: ответ прежнего «Обновить» в новый список не попадает.
    const auto fill = [this, iid, list] {
        const int generation = list->property("generation").toInt() + 1;
        list->setProperty("generation", generation);
        list->clear();
        auto *jobsHead = new QListWidgetItem(QStringLiteral("Задания"));
        jobsHead->setFlags(Qt::NoItemFlags);
        list->addItem(jobsHead);
        m_connection->request("GET", QStringLiteral("/partitions/jobs"), QJsonValue(), {{QStringLiteral("iid"), iid}}, list,
                              [list, generation](const ApiResult &result) {
                                  if (list->property("generation").toInt() != generation)
                                      return;
                                  int row = 1;
                                  const QJsonArray items = result.object().value(QStringLiteral("items")).toArray();
                                  if (!result.ok || items.isEmpty()) {
                                      auto *none = new QListWidgetItem(result.ok ? QStringLiteral("  нет") : result.message);
                                      none->setFlags(Qt::NoItemFlags);
                                      list->insertItem(row, none);
                                      return;
                                  }
                                  for (const QJsonValue &value : items) {
                                      const QJsonObject job = value.toObject();
                                      const QString when = QDateTime::fromSecsSinceEpoch(
                                          qint64(job.value(QStringLiteral("created")).toDouble())).toString(QStringLiteral("dd.MM.yyyy HH:mm"));
                                      auto *item = new QListWidgetItem(QStringLiteral("  %1: %2").arg(
                                          when, recoverystate::jobStateText(job.value(QStringLiteral("state")).toString())));
                                      item->setData(JobRole, job.value(QStringLiteral("id")).toString());
                                      item->setToolTip(recoverystate::stateText({}, job));
                                      list->insertItem(row++, item);
                                  }
                              });
        auto *sessionsHead = new QListWidgetItem(QStringLiteral("Сеансы на хосте"));
        sessionsHead->setFlags(Qt::NoItemFlags);
        list->addItem(sessionsHead);
        m_connection->request("GET", QStringLiteral("/partitions/recovery-logs/%1").arg(iid), QJsonValue(), {}, list,
                              [list, generation](const ApiResult &result) {
                                  if (list->property("generation").toInt() != generation)
                                      return;
                                  const QJsonArray items = result.object().value(QStringLiteral("items")).toArray();
                                  if (!result.ok || items.isEmpty()) {
                                      auto *none = new QListWidgetItem(result.ok ? QStringLiteral("  нет") : QStringLiteral("  ") + result.message);
                                      none->setFlags(Qt::NoItemFlags);
                                      none->setToolTip(result.message);
                                      list->addItem(none);
                                      return;
                                  }
                                  for (const QJsonValue &value : items) {
                                      const QJsonObject entry = value.toObject();
                                      const QString name = entry.value(QStringLiteral("name")).toString();
                                      auto *item = new QListWidgetItem(QStringLiteral("  %1 (%2 КиБ)").arg(
                                          name).arg((entry.value(QStringLiteral("size")).toInteger() + 1023) / 1024));
                                      item->setData(FileRole, name);
                                      list->addItem(item);
                                  }
                              });
    };
    connect(refresh, &QPushButton::clicked, dialog, fill);
    connect(list, &QListWidget::currentItemChanged, dialog, [this, iid, text](QListWidgetItem *item) {
        if (!item)
            return;
        const QString job = item->data(JobRole).toString();
        const QString name = item->data(FileRole).toString();
        if (job.isEmpty() && name.isEmpty())
            return;
        text->setPlainText(QStringLiteral("Чтение…"));
        if (!job.isEmpty()) {
            m_connection->request("GET", QStringLiteral("/partitions/jobs/%1/log").arg(job), QJsonValue(), {}, text,
                                  [text](const ApiResult &result) {
                                      if (!result.ok) {
                                          text->setPlainText(result.message);
                                          return;
                                      }
                                      QStringList lines;
                                      for (const QJsonValue &value : result.object().value(QStringLiteral("lines")).toArray()) {
                                          const QJsonObject line = value.toObject();
                                          lines << QStringLiteral("%1 %2").arg(
                                              QDateTime::fromSecsSinceEpoch(qint64(line.value(QStringLiteral("at")).toDouble()))
                                                  .toString(QStringLiteral("HH:mm:ss")),
                                              line.value(QStringLiteral("text")).toString());
                                      }
                                      text->setPlainText(lines.isEmpty() ? QStringLiteral("Журнал пуст") : lines.join(QLatin1Char('\n')));
                                  });
            return;
        }
        m_connection->request("GET", QStringLiteral("/partitions/recovery-logs/%1").arg(iid), QJsonValue(),
                              {{QStringLiteral("name"), name}}, text, [text](const ApiResult &result) {
                                  text->setPlainText(result.ok ? result.object().value(QStringLiteral("text")).toString()
                                                               : result.message);
                              });
    });
    fill();
    dialog->show();
    return dialog;
}

void PartitionEditorDialog::openRecoveryScreen()
{
    const auto name = m_names.value(m_iid, m_iid);
    openInstallerViewer(m_connection, m_iid, name, name, recovery::screenPort, {}, true);
}

void PartitionEditorDialog::openRecoveryConsole()
{
    const auto name = m_names.value(m_iid, m_iid);
    dno::openRecoveryConsole(m_connection, m_iid, name, name);
}

void PartitionEditorDialog::runRecovery(QAction *item)
{
    if (!item->isEnabled() || item->isSeparator())
        return;
    if (item == m_logsAction) {
        openRecoveryLogs();
        return;
    }
    const auto index = static_cast<recovery::Command>(item->data().toInt());
    const QString title = QStringLiteral("DNO Recovery");
    const auto host = m_iid;
    const auto name = m_names.value(host, host);
    QString label = item->text();
    if (label.endsWith(QChar(0x2026)))
        label.chop(1);
    const auto command = recovery::commands.at(index);
    const auto runId = QUuid::createUuid().toString(QUuid::Id128);
    QJsonObject body{{QStringLiteral("iid"), host}, {QStringLiteral("action"), command},
                     {QStringLiteral("run_id"), runId}};
    QString detail;
    if (index == recovery::Iso || item->property("chooseEfi").toBool()) {
        const auto filter = index == recovery::Iso ? QStringLiteral("ISO (*.iso)") : QStringLiteral("UKI (*.efi)");
        detail = QFileDialog::getOpenFileName(this, title, {}, filter);
        if (detail.isEmpty())
            return;
        body.insert(QStringLiteral("path"), detail);
    } else if (index == recovery::Boot) {
        detail = QStringLiteral("Программы закроются, пользователи будут отключены. Сохраните работу на хосте.");
    } else if (index == recovery::Install) {
        detail = QStringLiteral("Образ DNO Recovery из сборки ядра будет записан на раздел EFI хоста.");
    }
    const bool confirm = index != recovery::Status && index != recovery::Connect;
    if (confirm && QMessageBox::question(this, title, QStringLiteral("%1\n%2?\n%3").arg(name, label, detail),
                                       QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes)
        return;
    if (host != m_iid || host != m_hosts->singleCheckedIid() || !item->isEnabled())
        return;
    if (index == recovery::Boot) {
        startAgent(false, QStringLiteral("recovery"));
        return;
    }
    body.insert(QStringLiteral("confirm"), confirm);
    m_runBody = {};
    m_tabs->setCurrentWidget(m_log);
    setRunning(runId, command);
    appendLog(label);
    m_connection->request("POST", recovery::route, body, {}, this, [this, runId](const ApiResult &result) {
        if (!result.ok && runId == m_runId) {
            setRunning({}, {});
            m_status->setText(result.message);
            appendLog(result.message);
        }
    });
}

void PartitionEditorDialog::enterAgent()
{
    if (m_iid.isEmpty() || isRunning())
        return;
    const QJsonObject support = m_inspect.value(QStringLiteral("agent_support")).toObject();
    const QJsonObject network = support.value(QStringLiteral("network")).toObject();
    QString method = str(support, "method");
    const bool installable = !str(support, "install").isEmpty();
    const QString how = method == QLatin1String("grub")
                            ? QStringLiteral("одноразовым пунктом меню GRUB (перезагрузка через BIOS/UEFI)")
                            : QStringLiteral("через kexec (без перезагрузки через BIOS/UEFI, загрузчик не меняется)");
    QString text = QStringLiteral(
        "Перевести хост %1 в режим обслуживания?\n\n"
        "На хосте соберётся образ среды из памяти (его ядро, сеть, sshd и программы работы с дисками), затем хост "
        "перезапустится в неё %2. Пользователи будут отключены, программы закрыты.\n\n"
        "В режиме обслуживания диски не подключены: доступны изменения корня, /usr, /var и других занятых разделов. "
        "Адрес хоста останется прежним (%3). Без связи с ядром 30 минут хост сам вернётся в систему, "
        "выключение питания тоже возвращает систему.")
                       .arg(m_names.value(m_iid, m_iid), method.isEmpty() ? QStringLiteral("через kexec") : how,
                            str(network, "address"));
    QMessageBox box(QMessageBox::Question, windowTitleText, text, QMessageBox::Yes | QMessageBox::No, this);
    box.setDefaultButton(QMessageBox::No);
    box.button(QMessageBox::Yes)->setText(QStringLiteral("Перезапустить"));
    QCheckBox *install = nullptr;
    if (installable) {
        install = new QCheckBox(method.isEmpty() ? QStringLiteral("Установить на хост пакет kexec-tools (нужен для входа)")
                                                 : QStringLiteral("Установить kexec-tools и войти через kexec"));
        install->setChecked(method.isEmpty());
        box.setCheckBox(install);
    }
    if (box.exec() != QMessageBox::Yes)
        return;
    const bool doInstall = install && install->isChecked();
    if (method.isEmpty() && !doInstall) {
        QMessageBox::information(this, windowTitleText,
                                 QStringLiteral("Без kexec-tools войти нельзя: %1").arg(str(support.value(QStringLiteral("grub")).toObject(), "reason")));
        return;
    }
    startAgent(false, doInstall ? QStringLiteral("kexec") : method, doInstall);
}

void PartitionEditorDialog::leaveAgent()
{
    if (m_iid.isEmpty() || isRunning() || m_agents.value(m_iid).isEmpty())
        return;
    if (!m_ops.isEmpty()) {
        QMessageBox::information(this, windowTitleText, QStringLiteral("Сначала примените или очистите очередь."));
        return;
    }
    if (QMessageBox::question(this, windowTitleText,
                              QStringLiteral("Перезагрузить хост %1 в систему?").arg(m_names.value(m_iid, m_iid)),
                              QMessageBox::Yes | QMessageBox::No, QMessageBox::Yes)
        == QMessageBox::Yes)
        startAgent(true);
}

bool PartitionEditorDialog::startAgent(bool leave, const QString &method, bool installKexec)
{
    if (m_iid.isEmpty() || isRunning())
        return false;
    const QString runId = QUuid::createUuid().toString(QUuid::Id128);
    const QString action = leave ? QStringLiteral("agent_leave") : QStringLiteral("agent_enter");
    QJsonObject body{{QStringLiteral("run_id"), runId}, {QStringLiteral("action"), action}, {QStringLiteral("iid"), m_iid}};
    if (!leave) {
        body.insert(QStringLiteral("confirm"), true);
        if (!method.isEmpty())
            body.insert(QStringLiteral("method"), method);
        if (installKexec)
            body.insert(QStringLiteral("install_kexec"), true);
    }
    m_runBody = body;
    setRunning(runId, action);
    m_status->setText(leave ? QStringLiteral("Возврат в систему…")
                      : method == QLatin1String("recovery") ? QStringLiteral("Подключение по SSH для перезагрузки в Recovery…")
                                                            : QStringLiteral("Вход в режим обслуживания…"));
    m_tabs->setCurrentWidget(m_log);
    appendLog(m_status->text());
    m_connection->request("POST", QStringLiteral("/partitions/runs"), body, {}, this, [this, runId](const ApiResult &result) {
        if (result.ok || runId != m_runId)
            return;
        setRunning({}, {});
        m_status->setText(QStringLiteral("Не запущено: %1").arg(result.message));
        appendLog(m_status->text());
    });
    return true;
}

// --- Закрытие ----------------------------------------------------------------------------------

bool PartitionEditorDialog::confirmClose()
{
    if (qApp->property("dnoQuitting").toBool())
        return true;
    if (isRunning() && m_runAction.startsWith(QLatin1String("agent_"))) {
        return QMessageBox::question(this, windowTitleText,
                                     QStringLiteral("Хост перезагружается, ядро доведёт переход до конца без окна. Закрыть окно?"),
                                     QMessageBox::Yes | QMessageBox::No, QMessageBox::No) == QMessageBox::Yes;
    }
    if (isRunning() && m_runAction == QLatin1String("restore")) {
        return QMessageBox::question(this, windowTitleText,
                                     QStringLiteral("Восстановление из образа идёт и дойдёт до конца без окна. Закрыть окно?"),
                                     QMessageBox::Yes | QMessageBox::No, QMessageBox::No) == QMessageBox::Yes;
    }
    if (isRunning() && m_runAction == QLatin1String("save")) {
        return QMessageBox::question(this, windowTitleText,
                                     QStringLiteral("Образ сохраняется и дойдёт до конца без окна. Закрыть окно?"),
                                     QMessageBox::Yes | QMessageBox::No, QMessageBox::No) == QMessageBox::Yes;
    }
    if (isRunning() && m_runAction == QLatin1String("apply")) {
        return QMessageBox::question(this, windowTitleText,
                                     QStringLiteral("Операции выполняются на хосте и дойдут до конца без окна. Закрыть окно?"),
                                     QMessageBox::Yes | QMessageBox::No, QMessageBox::No) == QMessageBox::Yes;
    }
    if (!m_ops.isEmpty()) {
        return QMessageBox::question(this, windowTitleText,
                                     QStringLiteral("В очереди %1 невыполненных операций. Закрыть окно без них?").arg(m_ops.size()),
                                     QMessageBox::Yes | QMessageBox::No, QMessageBox::No) == QMessageBox::Yes;
    }
    return true;
}

void PartitionEditorDialog::saveState()
{
    m_settings->setValue(QStringLiteral("splitter"), m_split->saveState());
    m_settings->setValue(QStringLiteral("vsplitter"), m_vsplit->saveState());
    m_settings->setValue(QStringLiteral("header"), m_table->header()->saveState());
}

void PartitionEditorDialog::reject()
{
    if (!confirmClose())
        return;
    if (isRunning() && m_runAction == QLatin1String("inspect"))
        m_connection->request("POST", QStringLiteral("/partitions/runs/%1/cancel").arg(m_runId), QJsonObject(), {},
                              m_connection, [](const ApiResult &) {});
    saveState();
    QDialog::reject();
}

void PartitionEditorDialog::closeEvent(QCloseEvent *event)
{
    if (!confirmClose()) {
        event->ignore();
        return;
    }
    saveState();
    event->accept();
}

} // namespace dno
