#include "ui/settings/agentsdialog.h"
#include "core/coreconnection.h"
#include "core/sessionuser.h"
#include "ui/common/hintlabel.h"
#include "ui/common/hostpathdelegate.h"
#include "ui/common/machinelock.h"
#include "ui/main/devicetree.h"
#include "ui/settings/agenttasks.h"

#include <QApplication>
#include <QButtonGroup>
#include <QColor>
#include <QCheckBox>
#include <QClipboard>
#include <QComboBox>
#include <QDateTime>
#include <QDialogButtonBox>
#include <QFile>
#include <QFileDialog>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QRadioButton>
#include <QSaveFile>
#include <QScrollArea>
#include <QSpinBox>
#include <QTabWidget>
#include <QTimer>
#include <QFont>
#include <QStandardItem>
#include <QTableWidget>
#include <QToolButton>
#include "ui/common/icons.h"
#include <QVBoxLayout>

#include <algorithm>

namespace dno {

namespace agents {

QList<HostChoice> flattenHosts(const QJsonArray &tree, const QStringList &folder)
{
    QList<HostChoice> result;
    for (const QJsonValue &value : tree) {
        const QJsonObject node = value.toObject();
        if (node.value(QStringLiteral("kind")).toString() == QLatin1String("folder")) {
            result.append(flattenHosts(node.value(QStringLiteral("children")).toArray(),
                                       QStringList(folder) << node.value(QStringLiteral("name")).toString()));
            continue;
        }
        const QJsonObject host = node.value(QStringLiteral("host")).toObject();
        const QString iid = host.value(QStringLiteral("iid")).toString();
        if (!iid.isEmpty())
            result.append({iid, host.value(QStringLiteral("name")).toString(), host.value(QStringLiteral("host")).toString(), folder});
    }
    return result;
}

QString stateText(const QJsonObject &item, double now)
{
    const QString state = item.value(QStringLiteral("state")).toString();
    if (state == QLatin1String("rejected"))
        return QStringLiteral("Отклонён");
    if (item.value(QStringLiteral("host_removed")).toBool())
        return QStringLiteral("Хост удалён, ждёт привязки");
    if (state == QLatin1String("pending"))
        return QStringLiteral("Ждёт одобрения");
    if (item.value(QStringLiteral("online")).toBool())
        return QStringLiteral("На связи");
    const double last = item.value(QStringLiteral("last_seen")).toDouble();
    if (last <= 0)
        return QStringLiteral("Ещё не отчитывался");
    const qint64 minutes = qint64((now - last) / 60.0);
    if (minutes < 60)
        return QStringLiteral("Нет связи %1 мин").arg(std::max<qint64>(1, minutes));
    if (minutes < 48 * 60)
        return QStringLiteral("Нет связи %1 ч").arg(minutes / 60);
    return QStringLiteral("Нет связи %1 дн").arg(minutes / (24 * 60));
}

QString reasonText(const QString &reason)
{
    if (reason == QLatin1String("mac"))
        return QStringLiteral("совпадает MAC");
    if (reason == QLatin1String("address"))
        return QStringLiteral("совпадает адрес");
    if (reason == QLatin1String("name"))
        return QStringLiteral("совпадает имя");
    return reason;
}

namespace {

QString formatTime(double seconds)
{
    if (seconds <= 0)
        return QString();
    return QDateTime::fromMSecsSinceEpoch(qint64(seconds * 1000)).toString(QStringLiteral("dd.MM.yyyy HH:mm:ss"));
}

QString yesNo(bool value)
{
    return value ? QStringLiteral("да") : QStringLiteral("нет");
}

} // namespace

QStringList cellToolTips(const QJsonObject &item, const QString &hostPath)
{
    const QString state = item.value(QStringLiteral("state")).toString();
    const bool removed = item.value(QStringLiteral("host_removed")).toBool();
    const double lastSeen = item.value(QStringLiteral("last_seen")).toDouble();
    const QString lastText = lastSeen > 0 ? formatTime(lastSeen) : QStringLiteral("не было");

    // Хост: путь, адрес хоста и отметки привязки.
    QStringList host;
    if (!hostPath.isEmpty()) {
        host << hostPath;
        const QString address = item.value(QStringLiteral("host_address")).toString();
        if (!address.isEmpty())
            host << QStringLiteral("Адрес хоста: %1").arg(address);
        host << QStringLiteral("Агент выполняет задачи: %1").arg(yesNo(item.value(QStringLiteral("allow_jobs")).toBool()))
             << QStringLiteral("Агент обновляет адрес и MAC хоста: %1").arg(yesNo(item.value(QStringLiteral("update_host")).toBool()));
    } else if (removed) {
        host << QStringLiteral("Хост, к которому был привязан агент, удалён");
        host << QStringLiteral("Привязать к другому хосту: «Одобрить и привязать…»");
    } else {
        host << QStringLiteral("Агент не привязан к хосту");
        host << QStringLiteral("Привязать: «Одобрить и привязать…»");
    }

    // Компьютер: имя из отчёта и интерфейсы.
    QStringList machine{QStringLiteral("Имя компьютера из отчёта агента: %1")
                            .arg(item.value(QStringLiteral("hostname")).toString().isEmpty() ? QStringLiteral("-")
                                                                                             : item.value(QStringLiteral("hostname")).toString())};
    const QJsonArray interfaces = item.value(QStringLiteral("interfaces")).toArray();
    if (!interfaces.isEmpty()) {
        machine << QStringLiteral("Интерфейсы:");
        for (const QJsonValue &entry : interfaces) {
            const QJsonObject nic = entry.toObject();
            QStringList parts;
            for (const char *key : {"address", "mac"}) {
                const QString value = nic.value(QLatin1String(key)).toString();
                if (!value.isEmpty())
                    parts << value;
            }
            machine << QStringLiteral("  %1: %2").arg(nic.value(QStringLiteral("name")).toString(),
                                                     parts.isEmpty() ? QStringLiteral("-") : parts.join(QLatin1Char(' ')));
        }
    }

    // Состояние: что оно значит и что делать.
    QStringList status;
    if (state == QLatin1String("rejected"))
        status << QStringLiteral("Агент отклонён: его отчёты принимаются, но базу не меняют");
    else if (removed)
        status << QStringLiteral("Хост агента удалён: агент ждёт привязки к другому хосту");
    else if (state == QLatin1String("pending"))
        status << QStringLiteral("Агент зарегистрирован, но не привязан к хосту: одобрите его и выберите хост");
    else if (item.value(QStringLiteral("online")).toBool())
        status << QStringLiteral("Агент присылает отчёты вовремя");
    else if (lastSeen > 0)
        status << QStringLiteral("Отчётов нет дольше трёх тактов: хост выключен, нет сети или служба dno-agent остановлена");
    else
        status << QStringLiteral("Агент одобрен, но ещё не прислал ни одного отчёта");
    status << QStringLiteral("Последний отчёт: %1").arg(lastText);
    const QString origin = item.value(QStringLiteral("origin")).toString();
    if (origin == QLatin1String("wizard"))
        status << QStringLiteral("Установлен мастером настройки");
    else if (origin == QLatin1String("manual"))
        status << QStringLiteral("Установлен вручную по ключу регистрации");
    else if (origin == QLatin1String("clone"))
        status << QStringLiteral("Копия другого агента (тот же ключ на другой машине)");

    // Адрес: откуда пришёл отчёт.
    QStringList address{QStringLiteral("Адрес, с которого пришёл последний отчёт")};
    const QString routeMac = item.value(QStringLiteral("route_mac")).toString();
    if (!routeMac.isEmpty())
        address << QStringLiteral("MAC интерфейса связи с ядром: %1").arg(routeMac);

    // Версия скрипта агента.
    QStringList version{QStringLiteral("Версия агента: %1").arg(item.value(QStringLiteral("version")).toString().isEmpty()
                                                                    ? QStringLiteral("-")
                                                                    : item.value(QStringLiteral("version")).toString())};
    version << (item.value(QStringLiteral("outdated")).toBool()
                    ? QStringLiteral("Скрипт агента отличается от скрипта этого ядра: переустановите агента")
                    : QStringLiteral("Скрипт агента совпадает со скриптом этого ядра"));

    // Примечание целиком: столбец обрезает длинный текст.
    QStringList note;
    const QString noteText = item.value(QStringLiteral("note")).toString();
    if (item.value(QStringLiteral("outdated")).toBool())
        note << QStringLiteral("Скрипт агента устарел: переустановите агента");
    const QJsonArray suggestions = item.value(QStringLiteral("suggestions")).toArray();
    if (!suggestions.isEmpty())
        note << QStringLiteral("Похож на хосты (для привязки):");
    for (const QJsonValue &entry : suggestions) {
        const QJsonObject suggestion = entry.toObject();
        note << QStringLiteral("  %1 (%2)").arg(suggestion.value(QStringLiteral("name")).toString(),
                                               reasonText(suggestion.value(QStringLiteral("reason")).toString()));
    }
    if (!noteText.isEmpty())
        note << noteText;

    QStringList result(AgentsDialog::ColCount);
    result[AgentsDialog::ColHost] = host.join(QLatin1Char('\n'));
    result[AgentsDialog::ColMachine] = machine.join(QLatin1Char('\n'));
    result[AgentsDialog::ColState] = status.join(QLatin1Char('\n'));
    result[AgentsDialog::ColAddress] = address.join(QLatin1Char('\n'));
    result[AgentsDialog::ColVersion] = version.join(QLatin1Char('\n'));
    result[AgentsDialog::ColNote] = note.join(QLatin1Char('\n'));
    return result;
}

} // namespace agents

namespace {

constexpr int AgentIdRole = Qt::UserRole + 1;
constexpr int HostTrailRole = Qt::UserRole + 2; // путь хоста по дереву: папки и имя (HostPathDelegate)

} // namespace

AgentsDialog::AgentsDialog(CoreConnection *connection, QWidget *parent)
    : QDialog(parent), m_connection(connection)
{
    setSizeGripEnabled(true);
    setWindowTitle(QStringLiteral("Агенты хостов"));
    resize(900, 720);
    auto *layout = new QVBoxLayout(this);
    m_error = new QLabel;
    m_error->setWordWrap(true);
    m_error->setStyleSheet(QStringLiteral("color: #c0392b;"));
    m_error->hide();
    layout->addWidget(m_error);
    m_tabs = new QTabWidget;
    m_tasks = new AgentTasksWidget(connection);
    m_tabs->addTab(m_tasks, QStringLiteral("Задачи"));
    m_tabs->addTab(buildAgentsTab(), QStringLiteral("Агенты"));
    auto *serverScroll = new QScrollArea;
    serverScroll->setFrameShape(QFrame::NoFrame);
    serverScroll->setWidgetResizable(true);
    serverScroll->setWidget(buildServerTab());
    m_tabs->addTab(serverScroll, QStringLiteral("Сервер"));
    layout->addWidget(m_tabs, 1);
    auto *buttons = new QHBoxLayout;
    m_save = new QPushButton(QStringLiteral("Сохранить"));
    connect(m_save, &QPushButton::clicked, this, &AgentsDialog::saveSettings);
    m_close = new QPushButton(QStringLiteral("Закрыть"));
    connect(m_close, &QPushButton::clicked, this, &QDialog::accept);
    buttons->addStretch(1);
    buttons->addWidget(m_save);
    buttons->addWidget(m_close);
    layout->addLayout(buttons);
    reload();
    m_tasks->reload();
    // Пользователь службы без прав администратора: агентами и сервером управляет администратор.
    if (connection && !connection->canManageMachine()) {
        setWindowTitle(windowTitle() + QStringLiteral(" (только просмотр)"));
        m_tasks->setManageEnabled(false);
        auto lock = [this] { lockForViewing(this, {m_close, m_showAll, m_search}); };
        connect(this, &AgentsDialog::loaded, this, lock);
        lock();
    }
}

QWidget *AgentsDialog::buildAgentsTab()
{
    auto *page = new QWidget;
    auto *layout = new QVBoxLayout(page);
    layout->addWidget(new HintLabel(QStringLiteral(
        "Агент хоста сам присылает ядру сведения о компьютере и держит запись хоста в актуальном виде (адрес, MAC). "
        "Агент, установленный мастером, привязан к своему хосту сразу; установленный пакетом dno-agent с ключом "
        "ручной установки ждёт одобрения.")));
    auto *filters = new QHBoxLayout;
    m_search = new QLineEdit;
    m_search->setPlaceholderText(QStringLiteral("Поиск: хост, компьютер, состояние, адрес, примечание"));
    m_search->setClearButtonEnabled(true);
    connect(m_search, &QLineEdit::textChanged, this, &AgentsDialog::fillTable);
    filters->addWidget(m_search, 1);
    m_showAll = new QCheckBox(QStringLiteral("Показать все"));
    m_showAll->setToolTip(QStringLiteral("Без отметки видны только агенты, ожидающие одобрения"));
    connect(m_showAll, &QCheckBox::toggled, this, &AgentsDialog::fillTable);
    filters->addWidget(m_showAll);
    layout->addLayout(filters);
    m_table = new QTableWidget(0, ColCount);
    m_table->setHorizontalHeaderLabels({QStringLiteral("Хост"), QStringLiteral("Компьютер"), QStringLiteral("Состояние"),
                                        QStringLiteral("Адрес"), QStringLiteral("Версия"), QStringLiteral("Примечание")});
    m_table->horizontalHeader()->setSectionResizeMode(ColNote, QHeaderView::Stretch);
    m_table->setItemDelegateForColumn(ColHost, new HostPathDelegate(HostTrailRole, m_table));
    m_table->verticalHeader()->setVisible(false);
    m_table->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_table->setSelectionMode(QAbstractItemView::SingleSelection);
    m_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_table->setSortingEnabled(true);
    connect(m_table, &QTableWidget::itemSelectionChanged, this, &AgentsDialog::updateButtons);
    connect(m_table, &QTableWidget::cellDoubleClicked, this, [this] {
        if (m_approveButton->isEnabled())
            approveSelected();
    });
    layout->addWidget(m_table, 1);
    auto *row = new QHBoxLayout;
    m_approveButton = new QPushButton(QStringLiteral("Одобрить и привязать…"));
    connect(m_approveButton, &QPushButton::clicked, this, &AgentsDialog::approveSelected);
    m_rejectButton = new QPushButton(QStringLiteral("Отклонить"));
    m_rejectButton->setToolTip(QStringLiteral("Отчёты агента принимаются, но базу не меняют"));
    connect(m_rejectButton, &QPushButton::clicked, this, [this] {
        const QString id = selectedItem().value(QStringLiteral("agent_id")).toString();
        if (!id.isEmpty())
            reject(id);
    });
    m_forgetButton = new QPushButton(QStringLiteral("Забыть"));
    m_forgetButton->setToolTip(QStringLiteral("Удалить запись агента: агент на хосте больше не будет принят и "
                                              "должен зарегистрироваться заново"));
    connect(m_forgetButton, &QPushButton::clicked, this, [this] {
        const QJsonObject item = selectedItem();
        const QString id = item.value(QStringLiteral("agent_id")).toString();
        if (!id.isEmpty()
            && confirm(QStringLiteral("Забыть агента"),
                       QStringLiteral("Забыть агента «%1»? Агент на хосте останется, но ядро его больше не примет.")
                           .arg(item.value(QStringLiteral("hostname")).toString())))
            forget(id);
    });
    m_uninstallButton = new QPushButton(QStringLiteral("Удалить с хоста"));
    m_uninstallButton->setToolTip(QStringLiteral("Остановить и удалить агента на хосте по SSH (учётные данные хоста), "
                                                 "затем забыть запись"));
    connect(m_uninstallButton, &QPushButton::clicked, this, &AgentsDialog::uninstallSelected);
    row->addWidget(m_approveButton);
    row->addWidget(m_rejectButton);
    row->addWidget(m_forgetButton);
    row->addWidget(m_uninstallButton);
    row->addStretch(1);
    layout->addLayout(row);
    updateButtons();
    return page;
}

QWidget *AgentsDialog::buildServerTab()
{
    auto *page = new QWidget;
    auto *layout = new QVBoxLayout(page);
    auto *statusBox = new QGroupBox(QStringLiteral("Сервер агентов"));
    auto *statusLayout = new QHBoxLayout(statusBox);
    m_serverStatus = new QLabel(QStringLiteral("Не запущен"));
    m_serverStatus->setStyleSheet(QStringLiteral("font-weight: bold;"));
    statusLayout->addWidget(m_serverStatus, 1);
    m_toggle = new QPushButton(QStringLiteral("Запустить"));
    connect(m_toggle, &QPushButton::clicked, this, &AgentsDialog::toggleServer);
    statusLayout->addWidget(m_toggle);
    layout->addWidget(statusBox);
    auto *conflictRow = new QHBoxLayout;
    m_conflict = new QLabel;
    m_conflict->setWordWrap(true);
    m_conflict->setStyleSheet(QStringLiteral("color: #c0392b;"));
    m_usePort = new QPushButton;
    connect(m_usePort, &QPushButton::clicked, this, [this] {
        if (m_suggestedPort <= 0)
            return;
        m_port->setValue(m_suggestedPort);
        m_enabled->setChecked(true);
        saveSettings();
    });
    conflictRow->addWidget(m_conflict, 1);
    conflictRow->addWidget(m_usePort);
    layout->addLayout(conflictRow);
    m_conflict->hide();
    m_usePort->hide();

    auto *form = new QFormLayout;
    layout->addLayout(form);
    m_enabled = new QCheckBox(QStringLiteral("Принимать агентов (запускать сервер вместе с ядром)"));
    form->addRow(m_enabled);
    m_port = new QSpinBox;
    m_port->setRange(1, 65535);
    m_port->setValue(8802);
    form->addRow(QStringLiteral("Порт:"), m_port);
    m_interval = new QSpinBox;
    m_interval->setRange(10, 3600);
    m_interval->setSuffix(QStringLiteral(" с"));
    form->addRow(QStringLiteral("Отчёт агента раз в:"), m_interval);
    m_address = new QLineEdit;
    m_address->setPlaceholderText(QStringLiteral("Авто: адреса этой машины"));
    form->addRow(QStringLiteral("Адрес ядра для агентов:"), m_address);
    form->addRow(new HintLabel(QStringLiteral(
        "Адрес или имя, по которому хосты достанут эту машину. Пусто: мастер подставляет адрес, по которому "
        "подключился к хосту, ключ ручной установки - все адреса машины.")));
    form->addRow(new HintLabel(QStringLiteral(
        "Адрес и MAC записи хоста агент обновляет, только если у хоста отмечено «Агент обновляет адрес и MAC» "
        "(вкладка «Агент» свойств хоста).")));
    for (QSpinBox *spin : {m_port, m_interval})
        connect(spin, &QSpinBox::valueChanged, this, [this] { m_settingsDirty = true; });
    connect(m_enabled, &QCheckBox::toggled, this, [this] { m_settingsDirty = true; });
    connect(m_address, &QLineEdit::textEdited, this, [this] { m_settingsDirty = true; });

    auto *keyBox = new QGroupBox(QStringLiteral("Ручная установка (пакет dno-agent)"));
    auto *keyLayout = new QVBoxLayout(keyBox);
    m_fingerprint = new QLabel;
    m_fingerprint->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_fingerprint->setWordWrap(true);
    keyLayout->addWidget(m_fingerprint);
    keyLayout->addWidget(new HintLabel(QStringLiteral(
        "Пакет и ключ регистрации - для установки агента без мастера. Порядок действий - кнопка «Как установить».")));
    m_enrollKey = new QLineEdit;
    m_enrollKey->setReadOnly(true);
    m_enrollKey->setEchoMode(QLineEdit::Password);
    keyLayout->addWidget(m_enrollKey);
    auto *keyButtons = new QHBoxLayout;
    m_copyKey = new QPushButton(QStringLiteral("Копировать ключ"));
    connect(m_copyKey, &QPushButton::clicked, this, [this] {
        if (!m_enrollKey->text().isEmpty())
            QApplication::clipboard()->setText(m_enrollKey->text());
    });
    m_newKey = new QPushButton(QStringLiteral("Новый ключ"));
    m_newKey->setToolTip(QStringLiteral("Прежний ключ перестанет действовать (зарегистрированные агенты работают дальше)"));
    connect(m_newKey, &QPushButton::clicked, this, &AgentsDialog::regenerateKey);
    m_saveScript = new QPushButton(QStringLiteral("Сохранить пакет dno-agent…"));
    m_saveScript->setToolTip(QStringLiteral("Пакет RPM агента для МОС 12 и 13 (тот же ставит мастер настройки)"));
    connect(m_saveScript, &QPushButton::clicked, this, &AgentsDialog::saveScript);
    m_manualHelp = new QToolButton;
    m_manualHelp->setIcon(icons::icon(QStringLiteral("menu_info")));
    m_manualHelp->setProperty("dnoIconKey", QStringLiteral("menu_info"));
    m_manualHelp->setText(QStringLiteral("Как установить"));
    m_manualHelp->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    m_manualHelp->setToolTip(QStringLiteral("Пошаговая инструкция ручной установки агента"));
    connect(m_manualHelp, &QToolButton::clicked, this, &AgentsDialog::showManualInstall);
    keyButtons->addWidget(m_copyKey);
    keyButtons->addWidget(m_newKey);
    keyButtons->addWidget(m_saveScript);
    keyButtons->addStretch(1);
    keyButtons->addWidget(m_manualHelp);
    keyLayout->addLayout(keyButtons);
    layout->addWidget(keyBox);
    layout->addStretch(1);
    return page;
}

QString AgentsDialog::manualInstallText()
{
    return QStringLiteral(
        "<ol style='margin: 0; -qt-list-indent: 1;'>"
        "<li>Проверьте, что сервер агентов запущен, а его порт на этой машине доступен с хоста.</li>"
        "<li>Нажмите «Сохранить пакет dno-agent…» и перенесите файл на хост.</li>"
        "<li>Нажмите «Копировать ключ». В ключе есть секрет регистрации: не публикуйте его.</li>"
        "<li>На хосте, в папке с пакетом, установите его:<br><code>sudo dnf install ./dno-agent-*.noarch.rpm</code></li>"
        "<li>Зарегистрируйте агента, вставив ключ вместо &lt;ключ&gt;:<br><code>sudo dno-agent enroll '&lt;ключ&gt;'</code></li>"
        "<li>На вкладке «Агенты» выберите новую запись и нажмите «Одобрить и привязать…».</li>"
        "<li>Убедитесь, что состояние стало «На связи». Если нет, на хосте выполните:<br>"
        "<code>systemctl status dno-agent.service</code><br><code>journalctl -u dno-agent.service -n 50</code></li>"
        "</ol>"
        "<p style='margin-bottom: 0;'>Массовая установка: вместо шага 5 до установки пакета запишите ключ в файл "
        "<code>/etc/dno-agent/enroll.key</code> (доступ только администратору).</p>");
}

void AgentsDialog::showManualInstall()
{
    QDialog help(this);
    help.setWindowTitle(QStringLiteral("Ручная установка агента"));
    auto *layout = new QVBoxLayout(&help);
    auto *text = new QLabel(manualInstallText());
    text->setTextFormat(Qt::RichText);
    text->setWordWrap(true);
    text->setTextInteractionFlags(Qt::TextSelectableByMouse);
    layout->addWidget(text);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close);
    buttons->button(QDialogButtonBox::Close)->setText(QStringLiteral("Закрыть"));
    connect(buttons, &QDialogButtonBox::rejected, &help, &QDialog::reject);
    layout->addWidget(buttons);
    help.resize(560, help.sizeHint().height());
    if (!m_quiet)
        help.exec();
}

void AgentsDialog::reload()
{
    m_connection->get(QStringLiteral("/agents"), this, [this](const ApiResult &result) {
        if (!result.ok) {
            m_error->setText(result.message);
            m_error->show();
            return;
        }
        m_connection->get(QStringLiteral("/hosts"), this, [this, document = result.object()](const ApiResult &hosts) {
            if (hosts.ok) {
                m_hostTree = hosts.object().value(QStringLiteral("tree")).toArray();
                m_hosts = agents::flattenHosts(m_hostTree);
            }
            applyDocument(document);
            if (!m_loaded) {
                m_loaded = true;
                loadEnrollKey();
            }
            emit loaded();
        });
    });
}

void AgentsDialog::applyDocument(const QJsonObject &document)
{
    m_items = document.value(QStringLiteral("items")).toArray();
    m_tasks->setAgents(m_items);
    m_now = document.value(QStringLiteral("now")).toDouble(double(QDateTime::currentSecsSinceEpoch()));
    const QString loadError = document.value(QStringLiteral("load_error")).toString();
    m_error->setText(loadError);
    m_error->setVisible(!loadError.isEmpty());
    // Поля, которые человек правит, не перезаписываются событием.
    if (!m_settingsDirty) {
        const QJsonObject s = document.value(QStringLiteral("settings")).toObject();
        m_enabled->setChecked(s.value(QStringLiteral("listen_enabled")).toBool());
        m_port->setValue(s.value(QStringLiteral("listen_port")).toInt(8802));
        m_interval->setValue(s.value(QStringLiteral("interval_sec")).toInt(60));
        m_address->setText(s.value(QStringLiteral("public_address")).toString());
        m_settingsDirty = false;
    }
    const QString fingerprint = document.value(QStringLiteral("fingerprint")).toString();
    m_fingerprint->setText(QStringLiteral("Отпечаток сертификата сервера: %1").arg(fingerprint.isEmpty() ? QStringLiteral("-") : fingerprint));
    updateServer(document.value(QStringLiteral("server")).toObject());
    fillTable();
}

void AgentsDialog::fillTable()
{
    const QString selected = selectedItem().value(QStringLiteral("agent_id")).toString();
    m_table->setSortingEnabled(false);
    m_table->setRowCount(0);
    const QString needle = m_search->text().trimmed();
    for (const QJsonValue &value : m_items) {
        const QJsonObject item = value.toObject();
        const QString state = item.value(QStringLiteral("state")).toString();
        if (!m_showAll->isChecked() && state != QLatin1String("pending"))
            continue;
        const int row = m_table->rowCount();
        m_table->insertRow(row);
        // Хост - полным путём по дереву: значками папок и хоста, текстом «Папка / Подпапка / Имя» (поиск, сортировка).
        QString host = item.value(QStringLiteral("host_name")).toString();
        QStringList trail;
        const QString hostIid = item.value(QStringLiteral("host_iid")).toString();
        for (const agents::HostChoice &choice : std::as_const(m_hosts))
            if (!hostIid.isEmpty() && choice.iid == hostIid) {
                trail = QStringList(choice.folder) << choice.name;
                host = trail.join(QStringLiteral(" / "));
                break;
            }
        if (trail.isEmpty() && !host.isEmpty())
            trail << host;
        QString note = item.value(QStringLiteral("note")).toString();
        if (item.value(QStringLiteral("outdated")).toBool())
            note = QStringLiteral("Скрипт агента устарел: переустановите агента") + (note.isEmpty() ? QString() : QStringLiteral("; ") + note);
        QStringList suggestions;
        for (const QJsonValue &entry : item.value(QStringLiteral("suggestions")).toArray()) {
            const QJsonObject suggestion = entry.toObject();
            suggestions << QStringLiteral("%1 (%2)").arg(suggestion.value(QStringLiteral("name")).toString(),
                                                         agents::reasonText(suggestion.value(QStringLiteral("reason")).toString()));
        }
        if (!suggestions.isEmpty())
            note = QStringLiteral("Похож на: ") + suggestions.join(QStringLiteral(", ")) + (note.isEmpty() ? QString() : QStringLiteral("; ") + note);
        const QStringList cells{host.isEmpty() ? QStringLiteral("-") : host, item.value(QStringLiteral("hostname")).toString(),
                                agents::stateText(item, m_now), item.value(QStringLiteral("address")).toString(),
                                item.value(QStringLiteral("version")).toString(), note};
        if (!needle.isEmpty() && !cells.join(QLatin1Char('\n')).contains(needle, Qt::CaseInsensitive)) {
            m_table->removeRow(row);
            continue;
        }
        const QStringList tooltips = agents::cellToolTips(item, trail.isEmpty() ? QString() : host);
        for (int column = 0; column < ColCount; ++column) {
            auto *cell = new QTableWidgetItem(cells.value(column));
            cell->setData(AgentIdRole, item.value(QStringLiteral("agent_id")).toString());
            cell->setToolTip(tooltips.value(column));
            m_table->setItem(row, column, cell);
        }
        if (!trail.isEmpty())
            m_table->item(row, ColHost)->setData(HostTrailRole, trail);
        if (state == QLatin1String("pending"))
            m_table->item(row, ColState)->setForeground(QColor(0xd3, 0x54, 0x00));
        else if (item.value(QStringLiteral("online")).toBool())
            m_table->item(row, ColState)->setForeground(QColor(0x27, 0xae, 0x60));
    }
    m_table->setSortingEnabled(true);
    m_table->resizeColumnsToContents();
    m_table->horizontalHeader()->setSectionResizeMode(ColNote, QHeaderView::Stretch);
    for (int row = 0; row < m_table->rowCount(); ++row) {
        if (m_table->item(row, 0)->data(AgentIdRole).toString() == selected) {
            m_table->selectRow(row);
            break;
        }
    }
    updateButtons();
}

QJsonObject AgentsDialog::selectedItem() const
{
    const QList<QTableWidgetItem *> selected = m_table ? m_table->selectedItems() : QList<QTableWidgetItem *>();
    if (selected.isEmpty())
        return {};
    const QString id = selected.first()->data(AgentIdRole).toString();
    for (const QJsonValue &value : m_items) {
        if (value.toObject().value(QStringLiteral("agent_id")).toString() == id)
            return value.toObject();
    }
    return {};
}

void AgentsDialog::updateButtons()
{
    if (!m_approveButton)
        return;
    const QJsonObject item = selectedItem();
    const bool any = !item.isEmpty();
    const bool manage = !m_connection || m_connection->canManageMachine();
    const QString state = item.value(QStringLiteral("state")).toString();
    m_approveButton->setEnabled(manage && any);
    m_approveButton->setText(state == QLatin1String("approved") ? QStringLiteral("Привязать к другому хосту…")
                                                                : QStringLiteral("Одобрить и привязать…"));
    m_rejectButton->setEnabled(manage && any && state != QLatin1String("rejected"));
    m_forgetButton->setEnabled(manage && any);
    m_uninstallButton->setEnabled(manage && any && !item.value(QStringLiteral("host_iid")).toString().isEmpty());
}

void AgentsDialog::updateServer(const QJsonObject &status)
{
    m_running = status.value(QStringLiteral("running")).toBool();
    m_suggestedPort = m_running ? 0 : status.value(QStringLiteral("suggested_port")).toInt();
    const bool conflict = !m_running && status.value(QStringLiteral("conflict")).isObject();
    m_conflict->setText(conflict ? status.value(QStringLiteral("error")).toString() : QString());
    m_conflict->setVisible(conflict);
    m_usePort->setText(QStringLiteral("Использовать порт %1").arg(m_suggestedPort));
    m_usePort->setVisible(conflict && m_suggestedPort > 0);
    if (m_running) {
        m_serverStatus->setText(QStringLiteral("Запущен, порт %1").arg(status.value(QStringLiteral("port")).toInt()));
        m_serverStatus->setStyleSheet(QStringLiteral("font-weight: bold; color: #27ae60;"));
        m_toggle->setText(QStringLiteral("Остановить"));
    } else {
        const QString error = status.value(QStringLiteral("error")).toString();
        m_serverStatus->setText(error.isEmpty() ? QStringLiteral("Остановлен") : QStringLiteral("Остановлен: %1").arg(error));
        m_serverStatus->setStyleSheet(QStringLiteral("font-weight: bold; color: #c0392b;"));
        m_toggle->setText(QStringLiteral("Запустить"));
    }
}

void AgentsDialog::handleEvent(const QString &type, const QJsonObject &data)
{
    if (type == QLatin1String("hosts.changed") || type == QLatin1String("agents.jobs")
        || type == QLatin1String("agents.schedules") || type == QLatin1String("commands.changed"))
        m_tasks->handleEvent(type, data);
    if (type == QLatin1String("agents.server"))
        updateServer(data);
    else if (type == QLatin1String("agents.changed") || type == QLatin1String("hosts.changed"))
        reload();
}

bool AgentsDialog::confirm(const QString &title, const QString &text)
{
    return m_quiet || QMessageBox::question(this, title, text) == QMessageBox::Yes;
}

void AgentsDialog::finishOperation(const ApiResult &result, const QString &done)
{
    if (!result.ok) {
        m_error->setText(result.message);
        m_error->show();
    } else {
        m_error->hide();
    }
    emit operationFinished(result.ok, result.ok ? done : result.message);
    reload();
}

void AgentsDialog::approve(const QString &agentId, const QString &hostIid, const QString &createName, bool replace)
{
    QJsonObject body{{QStringLiteral("replace"), replace}};
    if (hostIid.isEmpty())
        body.insert(QStringLiteral("create_host"), QJsonObject{{QStringLiteral("name"), createName},
                                                               {QStringLiteral("folder"), QJsonArray()}});
    else
        body.insert(QStringLiteral("host_iid"), hostIid);
    m_connection->request("POST", QStringLiteral("/agents/%1/approve").arg(agentId), body, {}, this,
                          [this, agentId, hostIid, createName](const ApiResult &result) {
                              if (result.code == QLatin1String("agent_host_taken") && !m_quiet
                                  && confirm(QStringLiteral("Хост занят"),
                                             result.message + QStringLiteral("\n\nЗаменить прежнего агента этим?"))) {
                                  approve(agentId, hostIid, createName, true);
                                  return;
                              }
                              finishOperation(result, QStringLiteral("Агент одобрен"));
                          });
}

void AgentsDialog::approveSelected()
{
    const QJsonObject item = selectedItem();
    const QString agentId = item.value(QStringLiteral("agent_id")).toString();
    if (agentId.isEmpty())
        return;
    // Выбор: хост из подсказок (первым), любой хост без агента или новый хост.
    QSet<QString> bound;
    for (const QJsonValue &value : m_items) {
        const QJsonObject other = value.toObject();
        if (other.value(QStringLiteral("agent_id")).toString() != agentId)
            bound.insert(other.value(QStringLiteral("host_iid")).toString());
    }
    QDialog dialog(this);
    dialog.setWindowTitle(QStringLiteral("Привязка агента «%1»").arg(item.value(QStringLiteral("hostname")).toString()));
    auto *layout = new QVBoxLayout(&dialog);
    auto *bindRadio = new QRadioButton(QStringLiteral("Привязать к хосту:"));
    // Хосты - деревом с радиокнопками: подсказки ядра выделены жирным, хосты с агентом подписаны.
    auto *search = new QLineEdit;
    search->setPlaceholderText(QStringLiteral("Поиск хоста"));
    search->setClearButtonEnabled(true);
    auto *tree = new DeviceTreeView;
    tree->setReadOnly(true);
    tree->setSingleCheck(true);
    tree->loadSnapshot(m_hostTree);
    tree->setMinimumSize(360, 260);
    QStringList hints;
    QString preferred;
    QSet<QString> suggested;
    for (const QJsonValue &value : item.value(QStringLiteral("suggestions")).toArray()) {
        const QJsonObject suggestion = value.toObject();
        const QString iid = suggestion.value(QStringLiteral("iid")).toString();
        const QString reason = agents::reasonText(suggestion.value(QStringLiteral("reason")).toString());
        if (QStandardItem *hostItem = tree->hostItem(iid)) {
            QFont font = hostItem->font();
            font.setBold(true);
            hostItem->setFont(font);
            hostItem->setToolTip(QStringLiteral("Подходит: %1").arg(reason));
            if (preferred.isEmpty())
                preferred = iid;
            suggested.insert(iid);
        }
        hints << QStringLiteral("%1 (%2) - %3").arg(suggestion.value(QStringLiteral("name")).toString(),
                                                    suggestion.value(QStringLiteral("host")).toString(), reason);
    }
    for (const QString &iid : std::as_const(bound)) {
        if (QStandardItem *hostItem = tree->hostItem(iid)) {
            hostItem->setText(hostItem->text() + QStringLiteral(" - есть агент"));
            hostItem->setToolTip(QStringLiteral("К хосту привязан другой агент: привязка заменит его"));
        }
    }
    const QString current = item.value(QStringLiteral("host_iid")).toString();
    if (!current.isEmpty() && tree->hostItem(current))
        preferred = current;
    if (QStandardItem *hostItem = tree->hostItem(preferred)) {
        hostItem->setCheckState(Qt::Checked);
        for (QStandardItem *parent = hostItem->parent(); parent; parent = parent->parent())
            tree->expand(parent->index());
        tree->setCurrentIndex(hostItem->index());
        QTimer::singleShot(0, tree, [tree, index = QPersistentModelIndex(hostItem->index())] {
            if (index.isValid())
                tree->scrollTo(index);
        });
    }
    const bool haveHosts = !m_hosts.isEmpty();
    auto *createRadio = new QRadioButton(QStringLiteral("Создать хост в корне дерева:"));
    auto *nameEdit = new QLineEdit(item.value(QStringLiteral("hostname")).toString().section(QLatin1Char('.'), 0, 0));
    auto *group = new QButtonGroup(&dialog);
    group->addButton(bindRadio);
    group->addButton(createRadio);
    (haveHosts ? bindRadio : createRadio)->setChecked(true);
    bindRadio->setEnabled(haveHosts);
    layout->addWidget(bindRadio);
    if (!hints.isEmpty())
        layout->addWidget(new HintLabel(QStringLiteral("Подходят по отчёту агента: %1").arg(hints.join(QStringLiteral("; ")))));
    auto *onlySuggested = new QCheckBox(QStringLiteral("Только подходящие"));
    onlySuggested->setToolTip(QStringLiteral("Хосты, которые ядро нашло по адресам, MAC и имени из отчёта агента"));
    onlySuggested->setEnabled(!suggested.isEmpty());
    auto *onlyFree = new QCheckBox(QStringLiteral("Только без агента"));
    onlyFree->setToolTip(QStringLiteral("Скрыть хосты, к которым привязан другой агент"));
    auto *filters = new QHBoxLayout;
    filters->addWidget(search, 1);
    filters->addWidget(onlySuggested);
    filters->addWidget(onlyFree);
    const auto refilter = [=] {
        const bool bySuggestion = onlySuggested->isChecked();
        const bool byFree = onlyFree->isChecked();
        if (bySuggestion || byFree)
            // Отмеченный хост виден всегда: иначе выбор пропал бы из вида.
            tree->setHostFilter([=](const QString &iid, const QJsonObject &) {
                return iid == tree->singleCheckedIid()
                       || ((!bySuggestion || suggested.contains(iid)) && (!byFree || !bound.contains(iid)));
            });
        else
            tree->setHostFilter({});
        tree->applyFilter(search->text());
    };
    connect(search, &QLineEdit::textChanged, &dialog, refilter);
    connect(onlySuggested, &QCheckBox::toggled, &dialog, refilter);
    connect(onlyFree, &QCheckBox::toggled, &dialog, refilter);
    layout->addLayout(filters);
    layout->addWidget(tree, 1);
    layout->addWidget(createRadio);
    layout->addWidget(nameEdit);
    layout->addWidget(new HintLabel(QStringLiteral(
        "Новый хост получает адрес и MAC из отчёта агента. Дальше агент обновляет адрес хоста сам (вкладка «Сервер»).")));
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    layout->addWidget(buttons);
    const auto sync = [=] {
        const bool binding = bindRadio->isChecked();
        search->setEnabled(binding);
        onlySuggested->setEnabled(binding && !suggested.isEmpty());
        onlyFree->setEnabled(binding);
        tree->setEnabled(binding);
        nameEdit->setEnabled(!binding);
        buttons->button(QDialogButtonBox::Ok)->setEnabled(binding ? !tree->singleCheckedIid().isEmpty()
                                                                  : !nameEdit->text().trimmed().isEmpty());
    };
    connect(bindRadio, &QRadioButton::toggled, &dialog, sync);
    connect(tree, &DeviceTreeView::checkedChanged, &dialog, sync);
    connect(nameEdit, &QLineEdit::textChanged, &dialog, sync);
    sync();
    dialog.resize(520, 560);
    if (dialog.exec() != QDialog::Accepted)
        return;
    if (bindRadio->isChecked())
        approve(agentId, tree->singleCheckedIid());
    else
        approve(agentId, QString(), nameEdit->text().trimmed());
}

void AgentsDialog::reject(const QString &agentId)
{
    m_connection->request("POST", QStringLiteral("/agents/%1/reject").arg(agentId), QJsonValue(), {}, this,
                          [this](const ApiResult &result) { finishOperation(result, QStringLiteral("Агент отклонён")); });
}

void AgentsDialog::forget(const QString &agentId)
{
    m_connection->request("DELETE", QStringLiteral("/agents/%1").arg(agentId), QJsonValue(), {}, this,
                          [this](const ApiResult &result) { finishOperation(result, QStringLiteral("Агент забыт")); });
}

void AgentsDialog::uninstallSelected()
{
    const QJsonObject item = selectedItem();
    const QString agentId = item.value(QStringLiteral("agent_id")).toString();
    if (agentId.isEmpty()
        || !confirm(QStringLiteral("Удалить агента"),
                    QStringLiteral("Остановить и удалить агента на хосте «%1» по SSH и забыть его запись?")
                        .arg(item.value(QStringLiteral("host_name")).toString())))
        return;
    m_uninstallButton->setEnabled(false);
    m_connection->request("POST", QStringLiteral("/agents/%1/uninstall").arg(agentId), QJsonValue(), {}, this,
                          [this](const ApiResult &result) { finishOperation(result, QStringLiteral("Агент удалён с хоста")); },
                          90'000);
}

void AgentsDialog::saveSettings()
{
    const QJsonObject body{{QStringLiteral("listen_enabled"), m_enabled->isChecked()},
                           {QStringLiteral("listen_port"), m_port->value()},
                           {QStringLiteral("interval_sec"), m_interval->value()},
                           {QStringLiteral("public_address"), m_address->text().trimmed()}};
    m_save->setEnabled(false);
    m_connection->request("PATCH", QStringLiteral("/agents/settings"), body, {}, this,
                          [this](const ApiResult &result) {
                              m_save->setEnabled(true);
                              if (result.ok) {
                                  m_settingsDirty = false;
                                  applyDocument(result.object());
                                  loadEnrollKey();
                              }
                              finishOperation(result, QStringLiteral("Настройки сохранены"));
                          },
                          60'000);
}

void AgentsDialog::toggleServer()
{
    const QString action = m_running ? QStringLiteral("stop") : QStringLiteral("start");
    m_toggle->setEnabled(false);
    m_connection->request("POST", QStringLiteral("/agents/server/%1").arg(action), QJsonValue(), {}, this,
                          [this](const ApiResult &result) {
                              m_toggle->setEnabled(true);
                              if (result.ok)
                                  updateServer(result.object().value(QStringLiteral("server")).toObject());
                              const bool ok = result.ok && result.object().value(QStringLiteral("ok")).toBool();
                              ApiResult shown = result;
                              if (result.ok && !ok) {
                                  shown.ok = false;
                                  shown.message = result.object().value(QStringLiteral("server")).toObject()
                                                      .value(QStringLiteral("error")).toString();
                                  if (shown.message.isEmpty())
                                      shown.message = QStringLiteral("Сервер агентов не запустился");
                              }
                              finishOperation(shown, QString());
                          },
                          60'000);
}

void AgentsDialog::loadEnrollKey()
{
    if (m_connection && !m_connection->canManageMachine())
        return;
    m_connection->get(QStringLiteral("/agents/enroll-key"), this, [this](const ApiResult &result) {
        if (result.ok)
            m_enrollKey->setText(result.object().value(QStringLiteral("enroll_key")).toString());
    });
}

void AgentsDialog::regenerateKey()
{
    if (!confirm(QStringLiteral("Новый ключ"),
                 QStringLiteral("Создать новый ключ ручной установки? Прежний перестанет действовать для новых регистраций.")))
        return;
    m_connection->request("POST", QStringLiteral("/agents/enroll-key/regenerate"), QJsonValue(), {}, this,
                          [this](const ApiResult &result) {
                              if (result.ok)
                                  m_enrollKey->setText(result.object().value(QStringLiteral("enroll_key")).toString());
                              finishOperation(result, QStringLiteral("Ключ заменён"));
                          });
}

void AgentsDialog::saveScript()
{
    // Имя файла с версией приходит с пакетом: сначала пакет, затем выбор места.
    m_saveScript->setEnabled(false);
    m_connection->get(QStringLiteral("/agents/package"), this, [this](const ApiResult &result) {
        m_saveScript->setEnabled(true);
        if (!result.ok) {
            finishOperation(result, QString());
            return;
        }
        const QString name = result.object().value(QStringLiteral("file_name")).toString();
        const QByteArray data = QByteArray::fromBase64(result.object().value(QStringLiteral("data")).toString().toLatin1());
        const QString path = QFileDialog::getSaveFileName(this, QStringLiteral("Пакет агента хоста"), name,
                                                          QStringLiteral("RPM (*.rpm)"));
        if (path.isEmpty())
            return;
        QSaveFile file(path);
        if (!file.open(QIODevice::WriteOnly) || file.write(data) != data.size() || !file.commit()) {
            ApiResult failed;
            failed.message = QStringLiteral("Не удалось записать %1").arg(path);
            finishOperation(failed, QString());
            return;
        }
        if (!m_quiet)
            QMessageBox::information(this, QStringLiteral("Пакет агента хоста"),
                                     QStringLiteral("Пакет сохранён. На хосте:\nsudo dnf install ./%1\nsudo dno-agent enroll '<ключ>'")
                                         .arg(name));
    });
}

} // namespace dno
