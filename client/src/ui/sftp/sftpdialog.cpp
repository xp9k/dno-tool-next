#include "ui/sftp/sftpdialog.h"

#include "core/coreconnection.h"
#include "ui/sftp/filepanel.h"
#include "ui/common/icons.h"
#include "ui/sftp/remotefilepreview.h"
#include "ui/sftp/remoteterminal.h"

#include <QAction>
#include <QCheckBox>
#include <QCloseEvent>
#include <QComboBox>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QFormLayout>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QShortcut>
#include <QSplitter>
#include <QStandardItem>
#include <QStatusBar>
#include <QTreeView>
#include <QUuid>
#include <QVBoxLayout>

#include <cmath>

namespace dno {

namespace {

// Биты прав в порядке сетки: пользователь, группа, остальные; чтение, запись, исполнение.
constexpr int PermissionBits[9] = {0400, 0200, 0100, 040, 020, 010, 04, 02, 01};

QString newId()
{
    return QUuid::createUuid().toString(QUuid::WithoutBraces).remove(QLatin1Char('-'));
}

// str(datetime.fromtimestamp(t)): секунды и, если есть, микросекунды.
QString pythonDateTime(double mtime)
{
    double seconds = std::floor(mtime);
    qint64 micro = qint64(std::llround((mtime - seconds) * 1e6));
    if (micro >= 1000000) {
        seconds += 1;
        micro -= 1000000;
    }
    const QDateTime time = QDateTime::fromSecsSinceEpoch(qint64(seconds));
    QString text = time.toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"));
    if (micro)
        text += QStringLiteral(".%1").arg(micro, 6, 10, QLatin1Char('0'));
    return text;
}

} // namespace

// --- RemoteFileInfoDialog --------------------------------------------------------------

RemoteFileInfoDialog::RemoteFileInfoDialog(const QString &path, int mode, QWidget *parent) : QDialog(parent)
{
    setSizeGripEnabled(true);
    setWindowTitle(QStringLiteral("Права: %1").arg(path));
    auto *layout = new QVBoxLayout(this);
    m_layout = layout;
    auto *octalRow = new QHBoxLayout;
    octalRow->addWidget(new QLabel(QStringLiteral("Числовое значение:")));
    m_octal = new QLineEdit;
    m_octal->setMaxLength(4);
    m_octal->setFixedWidth(80);
    m_octal->setAlignment(Qt::AlignCenter);
    // Начальное значение - из полного st_mode (с битами типа файла).
    m_octal->setText((QStringLiteral("0o") + QString::number(mode, 8)).right(3));
    connect(m_octal, &QLineEdit::textEdited, this, &RemoteFileInfoDialog::onOctalEdited);
    octalRow->addWidget(m_octal);
    octalRow->addStretch();
    layout->addLayout(octalRow);
    auto *grid = new QGridLayout;
    const QStringList roles{QStringLiteral("Пользователь"), QStringLiteral("Группа"), QStringLiteral("Остальные")};
    const QStringList labels{QStringLiteral("Чтение"), QStringLiteral("Запись"), QStringLiteral("Исполнение")};
    for (int i = 0; i < 3; ++i)
        grid->addWidget(new QLabel(roles[i]), i + 1, 0);
    for (int j = 0; j < 3; ++j)
        grid->addWidget(new QLabel(labels[j]), 0, j + 1);
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            auto *check = new QCheckBox;
            check->setChecked(mode & PermissionBits[i * 3 + j]);
            connect(check, &QCheckBox::toggled, this, &RemoteFileInfoDialog::onCheckChanged);
            m_checks[i * 3 + j] = check;
            grid->addWidget(check, i + 1, j + 1);
        }
    }
    layout->addLayout(grid);
    auto *buttons = new QHBoxLayout;
    auto *ok = new QPushButton(QStringLiteral("OK"));
    auto *cancel = new QPushButton(QStringLiteral("Отмена"));
    connect(ok, &QPushButton::clicked, this, &QDialog::accept);
    connect(cancel, &QPushButton::clicked, this, &QDialog::reject);
    buttons->addWidget(ok);
    buttons->addWidget(cancel);
    layout->addLayout(buttons);
}

void RemoteFileInfoDialog::setOwnership(const QJsonObject &attributes)
{
    if (m_owner)
        return;
    // Имя владельца, а если хост его не знает (нет в /etc/passwd) - число.
    auto nameOrNumber = [&attributes](const char *nameKey, const char *numberKey) {
        const QString name = attributes.value(QLatin1String(nameKey)).toString();
        if (!name.isEmpty())
            return name;
        const QJsonValue number = attributes.value(QLatin1String(numberKey));
        return number.isDouble() ? QString::number(qint64(number.toDouble())) : QString();
    };
    auto fill = [](QComboBox *combo, const QJsonArray &rows, const QString &current) {
        for (const QJsonValue &row : rows) {
            const QJsonArray pair = row.toArray();
            const QString name = pair.at(0).toString();
            if (name.isEmpty())
                continue;
            combo->addItem(name);
            combo->setItemData(combo->count() - 1, QStringLiteral("номер %1").arg(qint64(pair.at(1).toDouble())), Qt::ToolTipRole);
        }
        if (combo->findText(current) < 0 && !current.isEmpty())
            combo->insertItem(0, current);
        combo->setCurrentText(current);
    };
    m_ownerBase = nameOrNumber("owner", "uid");
    m_groupBase = nameOrNumber("group", "gid");
    m_owner = new QComboBox;
    m_group = new QComboBox;
    for (QComboBox *combo : {m_owner, m_group}) {
        combo->setEditable(true);
        combo->setInsertPolicy(QComboBox::NoInsert);
        combo->setMinimumContentsLength(18);
        combo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    }
    fill(m_owner, attributes.value(QStringLiteral("users")).toArray(), m_ownerBase);
    fill(m_group, attributes.value(QStringLiteral("groups")).toArray(), m_groupBase);
    m_owner->setToolTip(QStringLiteral("Имя пользователя хоста или его номер. Менять владельца может только root."));
    m_group->setToolTip(QStringLiteral("Имя группы хоста или её номер."));
    auto *box = new QGroupBox(QStringLiteral("Владелец"));
    auto *form = new QFormLayout(box);
    form->addRow(QStringLiteral("Пользователь:"), m_owner);
    form->addRow(QStringLiteral("Группа:"), m_group);
    // Раздел - перед строкой кнопок, она последняя.
    m_layout->insertWidget(m_layout->count() - 1, box);
}

QString RemoteFileInfoDialog::changedOwner() const
{
    const QString text = m_owner ? m_owner->currentText().trimmed() : QString();
    return text == m_ownerBase ? QString() : text;
}

QString RemoteFileInfoDialog::changedGroup() const
{
    const QString text = m_group ? m_group->currentText().trimmed() : QString();
    return text == m_groupBase ? QString() : text;
}

int RemoteFileInfoDialog::mode() const
{
    int value = 0;
    for (int i = 0; i < 9; ++i) {
        if (m_checks[i]->isChecked())
            value |= PermissionBits[i];
    }
    return value;
}

void RemoteFileInfoDialog::onCheckChanged()
{
    if (m_syncing)
        return;
    m_syncing = true;
    m_octal->setText(permissionsText(mode()));
    m_syncing = false;
}

void RemoteFileInfoDialog::onOctalEdited(const QString &text)
{
    if (m_syncing)
        return;
    // Как int(text.strip().lstrip("0o"), 8): ведущие нули и буквы «o» отбрасываются.
    QString clean = text.trimmed();
    while (!clean.isEmpty() && (clean[0] == QLatin1Char('0') || clean[0] == QLatin1Char('o')))
        clean.remove(0, 1);
    if (clean.isEmpty())
        clean = QStringLiteral("0");
    bool ok = false;
    const int value = clean.toInt(&ok, 8);
    if (!ok || value > 0777)
        return;
    m_syncing = true;
    for (int i = 0; i < 9; ++i)
        m_checks[i]->setChecked(value & PermissionBits[i]);
    m_syncing = false;
}

// --- SftpDialog ------------------------------------------------------------------------------

SftpDialog::SftpDialog(CoreConnection *connection, const QJsonObject &host, QWidget *parent)
    : QDialog(parent), m_connection(connection), m_host(host), m_dragId(newId())
{
    setSizeGripEnabled(true);
    const QString name = host.value(QStringLiteral("name")).toString();
    m_title = name.isEmpty() ? host.value(QStringLiteral("host")).toString() : name;
    setWindowTitle(QStringLiteral("SFTP - %1").arg(m_title));
    setWindowFlags(windowFlags() | Qt::WindowMinMaxButtonsHint | Qt::WindowFullscreenButtonHint);
    resize(980, 720);
    buildUi();
    setupShortcuts();
    connectAsync();
}

SftpDialog::~SftpDialog()
{
    closeCoreSession();
}

void SftpDialog::buildUi()
{
    auto *layout = new QVBoxLayout(this);
    m_splitter = new QSplitter(Qt::Vertical);
    m_splitter->setChildrenCollapsible(false);
    m_panes = new QSplitter(Qt::Horizontal);
    m_panes->setChildrenCollapsible(false);
    m_local = new FilePanel(false, this);
    m_panes->addWidget(m_local);
    m_remote = new FilePanel(true, this);
    m_panes->addWidget(m_remote);
    // Тумблер терминала на тулбаре удалённой панели (значок icon/icon_on).
    m_terminalAction = new QAction(icons::toggleIcon(QStringLiteral("icon")), QStringLiteral("Терминал"), this);
    m_terminalAction->setProperty("dnoIconKey", QStringLiteral("icon"));
    m_terminalAction->setProperty("dnoToggle", true);
    m_terminalAction->setCheckable(true);
    m_terminalAction->setChecked(false);
    m_terminalAction->setVisible(false);
    connect(m_terminalAction, &QAction::toggled, this, &SftpDialog::onTerminalToggled);
    m_remote->toolbar()->addSeparator();
    m_remote->toolbar()->addAction(m_terminalAction);
    m_splitter->addWidget(m_panes);
    m_terminal = new RemoteTerminalWidget(this);
    m_splitter->addWidget(m_terminal);
    m_terminal->hide();
    m_log = new QPlainTextEdit;
    m_log->setReadOnly(true);
    m_log->document()->setMaximumBlockCount(1500);
    m_log->setMaximumHeight(160);
    m_splitter->addWidget(m_log);
    m_splitter->setStretchFactor(0, 8);
    m_splitter->setStretchFactor(1, 3);
    m_splitter->setStretchFactor(2, 1);
    layout->addWidget(m_splitter);
    setupStatusBar(layout);

    connect(m_local, &FilePanel::activated, this, [this] { setActivePanel(m_local); });
    connect(m_remote, &FilePanel::activated, this, [this] { setActivePanel(m_remote); });
    // Навигация удалённой панели меняет каталог терминала; cd в терминале - каталог панели.
    connect(m_remote, &FilePanel::pathChanged, this, &SftpDialog::onRemotePathChanged);
    connect(m_terminal, &RemoteTerminalWidget::commandEntered, this, &SftpDialog::onTerminalCwdChanged);

    // Оболочку терминала держит ядро.
    TerminalBackend backend;
    backend.start = [this](std::function<void(bool, int)> done) {
        if (m_coreSession.isEmpty()) {
            done(false, 0);
            return;
        }
        m_connection->request(QByteArrayLiteral("POST"), sessionPath(QStringLiteral("/terminal")), QJsonObject(), {}, this,
                              [done](const ApiResult &result) {
                                  done(result.ok, result.object().value(QStringLiteral("terminal_id")).toInt());
                              });
    };
    backend.stop = [this] {
        if (!m_coreSession.isEmpty())
            m_connection->request(QByteArrayLiteral("DELETE"), sessionPath(QStringLiteral("/terminal")), {}, {}, this,
                                  [](const ApiResult &) {});
    };
    backend.send = [this](const QString &text) {
        if (!m_coreSession.isEmpty())
            m_connection->request(QByteArrayLiteral("POST"), sessionPath(QStringLiteral("/terminal/input")),
                                  QJsonObject{{QStringLiteral("data"), text}}, {}, this, [](const ApiResult &) {});
    };
    backend.resize = [this](int cols, int rows) {
        if (!m_coreSession.isEmpty())
            m_connection->request(QByteArrayLiteral("POST"), sessionPath(QStringLiteral("/terminal/resize")),
                                  QJsonObject{{QStringLiteral("cols"), cols}, {QStringLiteral("rows"), rows}}, {}, this,
                                  [](const ApiResult &) {});
    };
    m_terminal->view()->setBackend(backend);

    m_remote->setCurrentPathText(QString());
    m_remote->breadcrumb()->setPath(QStringLiteral("/"));
    setActivePanel(m_local);
    m_panes->setSizes({width() / 2, width() / 2});
}

void SftpDialog::setupStatusBar(QVBoxLayout *layout)
{
    m_statusBar = new QStatusBar;
    m_statusBar->setSizeGripEnabled(false);
    m_opLabel = new QLabel;
    m_opLabel->setMinimumWidth(110);
    m_opLabel->setAlignment(Qt::AlignCenter);
    m_opLabel->setVisible(false);
    m_statusLabel = new QLabel;
    m_statusLabel->setMinimumWidth(200);
    m_progress = new QProgressBar;
    m_progress->setRange(0, 100);
    m_progress->setMinimumWidth(260);
    m_progress->setMaximumWidth(440);
    m_progress->setTextVisible(true);
    m_progress->setVisible(false);
    m_cancelButton = new QPushButton(QStringLiteral("Отмена"));
    m_cancelButton->setVisible(false);
    connect(m_cancelButton, &QPushButton::clicked, this, &SftpDialog::cancelTransfer);
    m_reconnectButton = new QPushButton(QStringLiteral("Переподключить"));
    m_reconnectButton->setVisible(false);
    connect(m_reconnectButton, &QPushButton::clicked, this, &SftpDialog::reconnectToRemote);
    m_statusBar->addWidget(m_opLabel, 0);
    m_statusBar->addWidget(m_statusLabel, 1);
    m_statusBar->addPermanentWidget(m_progress, 0);
    m_statusBar->addPermanentWidget(m_cancelButton, 0);
    m_statusBar->addPermanentWidget(m_reconnectButton, 0);
    layout->addWidget(m_statusBar);
}

void SftpDialog::setupShortcuts()
{
    // Клавиши привязаны к деревьям панелей: работают при фокусе в панели и не
    // перехватывают клавиши встроенного терминала.
    const QList<QPair<QString, std::function<void(FilePanel *)>>> bindings{
        {QStringLiteral("Ctrl+R"), [](FilePanel *p) { p->refresh(); }},
        {QStringLiteral("F5"), [](FilePanel *p) { p->transferToOther(); }},
        {QStringLiteral("F7"), [](FilePanel *p) { p->createFolder(); }},
        {QStringLiteral("F8"), [](FilePanel *p) { p->deleteSelected(); }},
        {QStringLiteral("Delete"), [](FilePanel *p) { p->deleteSelected(); }},
        {QStringLiteral("F2"), [](FilePanel *p) { p->renameSelected(); }},
        {QStringLiteral("Alt+Up"), [](FilePanel *p) { p->goUp(); }},
        {QStringLiteral("Backspace"), [](FilePanel *p) { p->goBack(); }},
        {QStringLiteral("Ctrl+L"), [](FilePanel *p) { p->breadcrumb()->enterEdit(); }},
    };
    for (FilePanel *panel : {m_local, m_remote}) {
        for (const auto &[key, action] : bindings) {
            auto *shortcut = new QShortcut(QKeySequence(key), panel->view(), nullptr, nullptr, Qt::WidgetShortcut);
            connect(shortcut, &QShortcut::activated, this, [this, action] { action(activePanel()); });
        }
        auto *view = new QShortcut(QKeySequence(QStringLiteral("F3")), panel->view(), nullptr, nullptr, Qt::WidgetShortcut);
        connect(view, &QShortcut::activated, this, [this] {
            FilePanel *panel = activePanel();
            const QList<QStandardItem *> items = panel->selectedItems();
            if (items.size() == 1 && panel->isRemote())
                previewRemoteFile(items.first());
        });
        auto *tab = new QShortcut(QKeySequence(QStringLiteral("Tab")), panel->view(), nullptr, nullptr, Qt::WidgetShortcut);
        connect(tab, &QShortcut::activated, this, [this] { setActivePanel(m_active == m_local ? m_remote : m_local); });
    }
}

FilePanel *SftpDialog::activePanel() const
{
    return m_active ? m_active.data() : m_local;
}

void SftpDialog::setActivePanel(FilePanel *panel)
{
    m_active = panel;
    panel->view()->setFocus();
}

QString SftpDialog::sessionPath(const QString &tail) const
{
    return QStringLiteral("/sftp/sessions/%1%2").arg(m_coreSession, tail);
}

// --- Подключение ---------------------------------------------------------------------------

void SftpDialog::connectAsync()
{
    if (m_closing || m_connecting)
        return;
    m_statusLabel->setText(QStringLiteral("Подключение к %1...").arg(m_title));
    m_progress->setVisible(true);
    m_progress->setRange(0, 0);
    m_connecting = true;
    m_coreSession = QStringLiteral("%1-%2").arg(m_dragId).arg(++m_sessionCounter);
    const QJsonObject body{{QStringLiteral("session_id"), m_coreSession},
                           {QStringLiteral("iid"), m_host.value(QStringLiteral("iid")).toString()}};
    const QString session = m_coreSession;
    m_connection->request(QByteArrayLiteral("POST"), QStringLiteral("/sftp/sessions"), body, {}, this,
                          [this, session](const ApiResult &result) {
                              if (session != m_coreSession || m_closing)
                                  return;
                              if (!result.ok) {
                                  m_connecting = false;
                                  m_coreSession.clear();
                                  m_progress->setVisible(false);
                                  m_statusLabel->clear();
                                  onConnectionError(QStringLiteral("Ошибка подключения"), result.message);
                                  return;
                              }
                              // Локальная панель работает сразу: сеанс в ядре уже есть.
                              if (!m_localListed) {
                                  m_localListed = true;
                                  m_local->setInitialPath(localHomePath());
                              }
                          });
}

void SftpDialog::onConnected(const QString &home)
{
    m_connected = true;
    logOperation(QStringLiteral("Подключено к %1").arg(m_title));
    m_reconnectButton->setVisible(false);
    m_remote->setInitialPath(home);
    m_terminalAction->setVisible(true);
    m_terminalAction->setChecked(false);
    m_terminal->hide();
}

void SftpDialog::onConnectionError(const QString &title, const QString &message)
{
    m_terminal->stop();
    m_terminalAction->setVisible(false);
    m_terminalAction->setChecked(false);
    m_terminal->hide();
    QMessageBox::critical(this, title, message);
    logOperation(QStringLiteral("%1: %2").arg(title, message));
    m_reconnectButton->setVisible(true);
}

void SftpDialog::reconnectToRemote()
{
    if (operationBusy())
        return;
    m_remote->cancelListing();
    m_terminal->stop();
    closeCoreSession();
    m_connected = false;
    m_localListed = false;
    connectAsync();
}

void SftpDialog::closeCoreSession()
{
    if (m_coreSession.isEmpty())
        return;
    // Ядро отменяет всё, что идёт в сеансе, и закрывает соединение само.
    m_connection->request(QByteArrayLiteral("DELETE"), sessionPath(), {}, {}, m_connection, [](const ApiResult &) {});
    m_coreSession.clear();
}

void SftpDialog::connectionLost()
{
    if (m_closing)
        return;
    const bool wasActive = m_connected || m_connecting;
    m_coreSession.clear();
    m_connected = false;
    m_connecting = false;
    if (!m_opId.isEmpty()) {
        resetOperationUi();
        m_opId.clear();
    }
    m_progress->setVisible(false);
    m_statusLabel->clear();
    m_terminal->view()->abort(QStringLiteral("Сессия закрыта"));
    if (wasActive) {
        m_terminalAction->setVisible(false);
        m_terminalAction->setChecked(false);
        m_terminal->hide();
        logOperation(QStringLiteral("Ошибка подключения: нет связи с ядром"));
        m_reconnectButton->setVisible(true);
    }
}

void SftpDialog::handleEvent(const QString &type, const QJsonObject &data)
{
    if (m_coreSession.isEmpty() || data.value(QStringLiteral("session_id")).toString() != m_coreSession
        || data.value(QStringLiteral("client_id")).toString() != m_connection->clientId())
        return;
    if (type == QLatin1String("sftp.connected")) {
        m_connecting = false;
        m_progress->setVisible(false);
        m_statusLabel->clear();
        if (data.value(QStringLiteral("ok")).toBool())
            onConnected(data.value(QStringLiteral("home")).toString());
        else
            onConnectionError(QStringLiteral("Ошибка подключения"), data.value(QStringLiteral("error")).toString());
    } else if (type == QLatin1String("sftp.progress")) {
        if (data.value(QStringLiteral("op_id")).toString() == m_opId)
            onProgress(data.value(QStringLiteral("percent")).toInt(), data.value(QStringLiteral("message")).toString());
    } else if (type == QLatin1String("sftp.log")) {
        logOperation(data.value(QStringLiteral("message")).toString());
    } else if (type == QLatin1String("sftp.conflict")) {
        resolveConflict(data);
    } else if (type == QLatin1String("sftp.finished")) {
        if (data.value(QStringLiteral("op_id")).toString() == m_opId)
            onOperationFinished(data);
    } else if (type == QLatin1String("terminal.output")) {
        m_terminal->view()->handleOutput(data.value(QStringLiteral("terminal_id")).toInt(),
                                         data.value(QStringLiteral("data")).toString());
    } else if (type == QLatin1String("terminal.closed")) {
        m_terminal->view()->handleClosed(data.value(QStringLiteral("terminal_id")).toInt(),
                                         data.value(QStringLiteral("message")).toString());
    }
}

void SftpDialog::onTerminalToggled(bool checked)
{
    if (checked && m_connected && !m_terminal->view()->running())
        m_terminal->start(m_title, m_remote->currentPath().isEmpty() ? QStringLiteral("/") : m_remote->currentPath());
    m_terminal->setVisible(checked);
    if (checked) {
        m_terminal->updateSize();
        m_terminal->focusTerminal();
    }
}

void SftpDialog::onRemotePathChanged(const QString &path)
{
    if (path.isEmpty() || m_closing)
        return;
    m_terminal->view()->setShellCwd(path);
    if (m_terminal->followPanel()->isChecked())
        m_terminal->sendCd(path);
}

void SftpDialog::onTerminalCwdChanged(const QString &target)
{
    const std::optional<QString> resolved = m_terminal->view()->resolveCdTarget(target);
    if (!resolved || !m_connected || !m_terminal->followTerminal()->isChecked())
        return;
    if (m_remote->currentPath() != *resolved)
        m_remote->navigate(*resolved);
}

// --- Журнал ------------------------------------------------------------------------------------

void SftpDialog::logOperation(const QString &message)
{
    const QString stamp = QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"));
    m_log->appendPlainText(QStringLiteral("[%1] %2").arg(stamp, message));
}

// --- Листинг ------------------------------------------------------------------------------------

void SftpDialog::listDirectory(FilePanel *panel, const QString &path, ListCallback callback)
{
    if (m_coreSession.isEmpty())
        return;
    const QJsonObject body{{QStringLiteral("path"), path},
                           {QStringLiteral("remote"), panel->isRemote()},
                           {QStringLiteral("panel"), panel->isRemote() ? QStringLiteral("remote") : QStringLiteral("local")}};
    m_connection->request(QByteArrayLiteral("POST"), sessionPath(QStringLiteral("/list")), body, {}, panel,
                          [callback](const ApiResult &result) {
                              if (!result.ok) {
                                  callback(false, false, QString(), {}, result.message);
                                  return;
                              }
                              const QJsonObject reply = result.object();
                              callback(reply.value(QStringLiteral("ok")).toBool(), reply.value(QStringLiteral("cancelled")).toBool(),
                                       reply.value(QStringLiteral("path")).toString(),
                                       reply.value(QStringLiteral("entries")).toArray(),
                                       reply.value(QStringLiteral("error")).toString());
                          });
}

// --- Операции -----------------------------------------------------------------------------------

bool SftpDialog::operationBusy()
{
    if (m_closing)
        return true;
    if (!m_opId.isEmpty() || m_connecting) {
        QMessageBox::information(this, QStringLiteral("Операция выполняется"),
                                 QStringLiteral("Дождитесь завершения или отмените текущую операцию."));
        return true;
    }
    return false;
}

void SftpDialog::transferItems(FilePanel *source, const QList<QStandardItem *> &items)
{
    if (items.isEmpty())
        return;
    if (source->isRemote())
        queueTransfer(items, source->currentPath(), m_local->currentPath(), false);
    else
        queueTransfer(items, source->currentPath(), m_remote->currentPath(), true);
}

void SftpDialog::queueTransfer(const QList<QStandardItem *> &items, const QString &sourceBase,
                               const QString &destinationBase, bool upload)
{
    if (operationBusy() || !m_connected)
        return;
    QJsonArray tasks;
    for (QStandardItem *item : items) {
        const QString name = item->text();
        // Удалённый путь потомка проверяет имя по правилам хоста, локальный при
        // скачивании - ещё и по правилам Windows.
        QString problem = validateFileName(name, false);
        if (problem.isEmpty() && !upload)
            problem = validateFileName(name, true);
        if (!problem.isEmpty()) {
            QMessageBox::critical(this, QStringLiteral("Ошибка пути"), problem);
            return;
        }
        const QString sourcePath = upload ? localChildPath(sourceBase, name) : remoteChildPath(sourceBase, name);
        const QString destination = upload ? remoteChildPath(destinationBase, name) : localChildPath(destinationBase, name);
        tasks.append(QJsonObject{{QStringLiteral("source"), sourcePath},
                                 {QStringLiteral("destination"), destination},
                                 {QStringLiteral("is_dir"), item->data(IsDirRole).toBool()}});
    }
    startTransfer(tasks, upload, false);
}

void SftpDialog::startTransfer(const QJsonArray &items, bool upload, bool local)
{
    const QString badge = upload ? QStringLiteral("Загрузка") : QStringLiteral("Скачивание");
    startOperation(QStringLiteral("transfer"),
                   QJsonObject{{QStringLiteral("items"), items}, {QStringLiteral("upload"), upload}, {QStringLiteral("local"), local}},
                   badge, QStringLiteral("%1: %2 объектов").arg(badge).arg(items.size()));
}

void SftpDialog::transferDrop(const QJsonArray &items, const QString &destination, bool upload)
{
    if (operationBusy() || !m_connected)
        return;
    QJsonArray tasks;
    for (const QJsonValue &value : items) {
        const QJsonObject item = value.toObject();
        const QString name = item.value(QStringLiteral("name")).toString();
        const QString problem = validateFileName(name, !upload);
        if (problem.isEmpty() == false || !item.value(QStringLiteral("path")).isString()) {
            QMessageBox::critical(this, QStringLiteral("Ошибка переноса"), problem);
            return;
        }
        tasks.append(QJsonObject{{QStringLiteral("source"), item.value(QStringLiteral("path")).toString()},
                                 {QStringLiteral("destination"),
                                  upload ? remoteChildPath(destination, name) : localChildPath(destination, name)},
                                 {QStringLiteral("is_dir"), item.value(QStringLiteral("is_dir")).toBool()}});
    }
    startTransfer(tasks, upload, false);
}

void SftpDialog::uploadExternalToRemote(const QStringList &paths, const QString &remoteDir)
{
    if (operationBusy() || !m_connected)
        return;
    QJsonArray tasks;
    for (const QString &path : paths) {
        const QString name = QFileInfo(path).fileName();
        const QString problem = validateFileName(name, false);
        if (!problem.isEmpty()) {
            QMessageBox::critical(this, QStringLiteral("Ошибка пути"), problem);
            return;
        }
        tasks.append(QJsonObject{{QStringLiteral("source"), path}, {QStringLiteral("destination"), remoteChildPath(remoteDir, name)}});
    }
    startTransfer(tasks, true, false);
}

bool SftpDialog::confirmDelete(const QList<QStandardItem *> &items)
{
    if (items.isEmpty())
        return false;
    if (items.size() == 1) {
        QStandardItem *item = items.first();
        const bool directory = item->data(IsDirRole).toBool();
        const QString text = QStringLiteral("Удалить %1 '%2'%3?")
                                 .arg(directory ? QStringLiteral("папку") : QStringLiteral("файл"), item->text(),
                                      directory ? QStringLiteral(" и всё её содержимое") : QString());
        return QMessageBox::question(this, QStringLiteral("Подтверждение удаления"), text, QMessageBox::Yes | QMessageBox::No)
               == QMessageBox::Yes;
    }
    return QMessageBox::question(this, QStringLiteral("Подтверждение удаления"),
                                 QStringLiteral("Удалить %1 объектов?").arg(items.size()), QMessageBox::Yes | QMessageBox::No)
           == QMessageBox::Yes;
}

void SftpDialog::deleteLocalItems(const QList<QStandardItem *> &items)
{
    if (operationBusy() || !confirmDelete(items))
        return;
    QJsonArray paths;
    for (QStandardItem *item : items)
        paths.append(QJsonArray{localChildPath(m_local->currentPath(), item->text()), item->data(IsDirRole).toBool()});
    startOperation(QStringLiteral("delete"), QJsonObject{{QStringLiteral("paths"), paths}, {QStringLiteral("remote"), false}},
                   QStringLiteral("Удаление"), QStringLiteral("Удаление %1 объектов").arg(paths.size()));
}

void SftpDialog::deleteRemoteItems(const QList<QStandardItem *> &items)
{
    if (operationBusy() || !m_connected || !confirmDelete(items))
        return;
    QJsonArray paths;
    for (QStandardItem *item : items) {
        const QString problem = validateFileName(item->text(), false);
        if (!problem.isEmpty()) {
            QMessageBox::critical(this, QStringLiteral("Ошибка пути"), problem);
            return;
        }
        paths.append(QJsonArray{remoteChildPath(m_remote->currentPath(), item->text()), item->data(IsDirRole).toBool()});
    }
    startOperation(QStringLiteral("delete"), QJsonObject{{QStringLiteral("paths"), paths}, {QStringLiteral("remote"), true}},
                   QStringLiteral("Удаление"), QStringLiteral("Удаление %1 объектов").arg(paths.size()));
}

void SftpDialog::runFileAction(bool remote, const QString &operation, const QList<QPair<QString, QString>> &paths, int mode,
                               const QJsonObject &extra)
{
    if (operationBusy() || (remote && !m_connected))
        return;
    QJsonArray list;
    for (const auto &[source, destination] : paths)
        list.append(QJsonArray{source, destination});
    m_opOperation = operation;
    m_opPath = paths.isEmpty() ? QString() : paths.first().first;
    QJsonObject options{{QStringLiteral("remote"), remote}, {QStringLiteral("operation"), operation},
                        {QStringLiteral("paths"), list}, {QStringLiteral("mode"), mode}};
    for (auto it = extra.begin(); it != extra.end(); ++it)
        options.insert(it.key(), it.value());
    startOperation(QStringLiteral("file"), options, QStringLiteral("Файлы"),
                   QStringLiteral("Файловая операция: %1").arg(operation));
}

void SftpDialog::runArchive(const QString &operation, bool remote, const QString &path, const QString &archive)
{
    if (operationBusy() || (remote && !m_connected))
        return;
    const QString badge = operation == QLatin1String("pack") ? QStringLiteral("Архивация") : QStringLiteral("Распаковка");
    startOperation(QStringLiteral("archive"),
                   QJsonObject{{QStringLiteral("operation"), operation}, {QStringLiteral("remote"), remote},
                               {QStringLiteral("path"), path}, {QStringLiteral("archive_path"), archive}},
                   badge, QStringLiteral("%1: %2 → %3").arg(badge, path, archive));
}

void SftpDialog::startOperation(const QString &kind, const QJsonObject &options, const QString &badge,
                                const QString &description)
{
    if (operationBusy() || m_coreSession.isEmpty())
        return;
    m_opId = newId();
    m_opKind = kind;
    if (kind != QLatin1String("file")) {
        m_opOperation.clear();
        m_opPath.clear();
    }
    m_progress->setRange(0, 0);
    m_progress->setVisible(true);
    m_cancelButton->setVisible(true);
    m_cancelButton->setEnabled(true);
    m_opLabel->setText(badge);
    m_opLabel->setVisible(true);
    m_statusLabel->setText(description);
    const QString opId = m_opId;
    m_connection->request(QByteArrayLiteral("POST"), sessionPath(QStringLiteral("/operations")),
                          QJsonObject{{QStringLiteral("op_id"), opId}, {QStringLiteral("kind"), kind}, {QStringLiteral("options"), options}},
                          {}, this, [this, opId](const ApiResult &result) {
                              if (result.ok || opId != m_opId)
                                  return;
                              // Ядро операцию не приняло: итог с ошибкой сразу.
                              resetOperationUi();
                              m_opId.clear();
                              logOperation(result.message);
                              if (!m_closing)
                                  QMessageBox::critical(this, QStringLiteral("Операция завершена с ошибками"), result.message);
                          });
}

void SftpDialog::onProgress(int percent, const QString &message)
{
    if (percent < 0) {
        // Подготовка: бегущий индикатор вместо застывших 0%.
        m_progress->setRange(0, 0);
        m_progress->setFormat(QStringLiteral("подготовка..."));
    } else {
        m_progress->setRange(0, 100);
        m_progress->setValue(std::max(0, std::min(100, percent)));
        m_progress->setFormat(QStringLiteral("%p%"));
    }
    m_statusLabel->setText(message);
    m_statusLabel->setToolTip(message);
}

void SftpDialog::cancelTransfer()
{
    if (m_opId.isEmpty() || m_coreSession.isEmpty())
        return;
    m_connection->request(QByteArrayLiteral("POST"), sessionPath(QStringLiteral("/operations/%1/cancel").arg(m_opId)), QJsonObject(),
                          {}, this, [](const ApiResult &) {});
    m_statusLabel->setText(QStringLiteral("Отмена операции..."));
    m_cancelButton->setEnabled(false);
}

void SftpDialog::resolveConflict(const QJsonObject &data)
{
    const QString conflictId = data.value(QStringLiteral("conflict_id")).toString();
    auto answer = [this, conflictId](const QString &decision, bool applyAll) {
        if (m_coreSession.isEmpty())
            return;
        m_connection->request(QByteArrayLiteral("POST"), sessionPath(QStringLiteral("/conflicts/%1").arg(conflictId)),
                              QJsonObject{{QStringLiteral("decision"), decision}, {QStringLiteral("apply_all"), applyAll}}, {},
                              this, [](const ApiResult &) {});
    };
    if (m_closing || m_opId.isEmpty() || data.value(QStringLiteral("op_id")).toString() != m_opId || !m_cancelButton->isEnabled()) {
        answer(QStringLiteral("cancel"), false);
        return;
    }
    const bool directory = data.value(QStringLiteral("is_dir")).toBool();
    QMessageBox box(this);
    box.setWindowTitle(QStringLiteral("Объект существует"));
    box.setText(QStringLiteral("Уже существует: %1").arg(data.value(QStringLiteral("destination")).toString()));
    box.setInformativeText(directory ? QStringLiteral("Объединить каталоги? Совпадения файлов проверяются отдельно.")
                                     : QStringLiteral("Заменить существующий файл после успешного копирования?"));
    QPushButton *replace = box.addButton(directory ? QStringLiteral("Объединить") : QStringLiteral("Заменить"), QMessageBox::AcceptRole);
    QPushButton *skip = box.addButton(QStringLiteral("Пропустить"), QMessageBox::NoRole);
    box.addButton(QStringLiteral("Отменить операцию"), QMessageBox::RejectRole);
    box.setDefaultButton(skip);
    auto *checkbox = new QCheckBox(QStringLiteral("Применить ко всем таким конфликтам"), &box);
    box.setCheckBox(checkbox);
    box.exec();
    const QString decision = box.clickedButton() == replace ? QStringLiteral("replace")
                             : box.clickedButton() == skip  ? QStringLiteral("skip")
                                                            : QStringLiteral("cancel");
    answer(decision, checkbox->isChecked());
}

void SftpDialog::resetOperationUi()
{
    m_progress->setVisible(false);
    m_cancelButton->setVisible(false);
    m_statusLabel->clear();
    m_opLabel->clear();
    m_opLabel->setVisible(false);
}

void SftpDialog::onOperationFinished(const QJsonObject &data)
{
    const QString kind = m_opKind;
    const QString operation = m_opOperation;
    const QString path = m_opPath;
    m_opId.clear();
    resetOperationUi();
    const QJsonObject result = data.value(QStringLiteral("result")).toObject();
    const QString message = result.value(QStringLiteral("message")).toString();
    logOperation(message);
    if (m_closing)
        return;
    const bool success = result.value(QStringLiteral("success")).toBool();
    if (!result.value(QStringLiteral("errors")).toArray().isEmpty())
        QMessageBox::critical(this, QStringLiteral("Операция завершена с ошибками"), message);
    m_local->refresh();
    m_remote->refresh();
    const bool fileKind = kind == QLatin1String("file");
    // Права после смены владельца: сменившийся владелец мог сбросить их, поэтому они идут вторыми.
    const QString pendingPath = m_pendingModePath;
    const int pendingMode = m_pendingMode;
    m_pendingModePath.clear();
    m_pendingMode = -1;
    if (fileKind && operation == QLatin1String("chown") && success && pendingMode >= 0 && !m_closing)
        runFileAction(true, QStringLiteral("chmod"), {{pendingPath, QString()}}, pendingMode);
    if (fileKind && operation == QLatin1String("stat") && success)
        editRemoteAttributes(path, data.value(QStringLiteral("attributes")).toObject());
}

void SftpDialog::editRemoteAttributes(const QString &path, const QJsonObject &attributes)
{
    const QJsonValue mode = attributes.value(QStringLiteral("mode"));
    if (!mode.isDouble()) {
        QMessageBox::critical(this, QStringLiteral("Права доступа"), QStringLiteral("Сервер не вернул текущие права."));
        return;
    }
    RemoteFileInfoDialog dialog(path, int(qint64(mode.toDouble())), this);
    dialog.setOwnership(attributes);
    if (dialog.exec() != QDialog::Accepted)
        return;
    const QString owner = dialog.changedOwner();
    const QString group = dialog.changedGroup();
    if (owner.isEmpty() && group.isEmpty()) {
        runFileAction(true, QStringLiteral("chmod"), {{path, QString()}}, dialog.mode());
        return;
    }
    m_pendingModePath = path;
    m_pendingMode = dialog.mode();
    QJsonObject extra;
    extra.insert(QStringLiteral("owner"), owner.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(owner));
    extra.insert(QStringLiteral("group"), group.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(group));
    runFileAction(true, QStringLiteral("chown"), {{path, QString()}}, dialog.mode(), extra);
    if (m_opId.isEmpty()) {  // операция не началась (занято, нет соединения): права не ждут её итога
        m_pendingModePath.clear();
        m_pendingMode = -1;
    }
}

// --- Просмотр, свойства, права ---------------------------------------------------------------

void SftpDialog::previewRemoteFile(QStandardItem *item)
{
    if (item->data(IsDirRole).toBool()) {
        QMessageBox::information(this, QStringLiteral("Просмотр"), QStringLiteral("Просмотр доступен только для файлов."));
        return;
    }
    if (!m_connected)
        return;
    const QString name = item->text();
    const QString remotePath = remoteChildPath(m_remote->currentPath(), name);
    RemoteFilePreviewDialog dialog(name, remotePath, m_connection, sessionPath(), this);
    dialog.exec();
    m_remote->refresh();
}

void SftpDialog::showRemoteInfo(QStandardItem *item)
{
    if (operationBusy() || !m_connected)
        return;
    runFileAction(true, QStringLiteral("stat"), {{remoteChildPath(m_remote->currentPath(), item->text()), QString()}});
}

void SftpDialog::showLocalInfo(QStandardItem *item)
{
    const QString path = localChildPath(m_local->currentPath(), item->text());
    const QVariant mode = item->data(FileModeRole);
    const QVariant mtime = item->data(FileMtimeRole);
    if (!mode.isValid() || !mtime.isValid() || !QFileInfo::exists(path)) {
        QMessageBox::critical(this, QStringLiteral("Ошибка"),
                              QStringLiteral("[WinError 2] Не удается найти указанный файл: %1").arg(pythonRepr(path)));
        return;
    }
    const QString info = QStringLiteral("Путь: %1\nРазмер: %2 байт\nПрава: %3\nИзменён: %4")
                             .arg(path)
                             .arg(item->data(FileSizeRole).toLongLong())
                             .arg(QString::number(mode.toLongLong(), 8).right(3))
                             .arg(pythonDateTime(mtime.toDouble()));
    QMessageBox::information(this, QStringLiteral("Свойства файла"), info);
    logOperation(QStringLiteral("Просмотрены свойства: %1").arg(path));
}

// --- Закрытие --------------------------------------------------------------------------------------

void SftpDialog::closeEvent(QCloseEvent *event)
{
    done(QDialog::Rejected);
    // Окно закрывается - событие принимается: иначе выход из программы (он закрывает все
    // окна) счёл бы, что окно отказалось закрыться. Отказ - только при «Нет» на вопрос.
    if (m_closing)
        event->accept();
    else
        event->ignore();
}

void SftpDialog::reject()
{
    done(QDialog::Rejected);
}

void SftpDialog::done(int result)
{
    if (m_closing)
        return;
    if (!m_opId.isEmpty()) {
        const QMessageBox::StandardButton answer = QMessageBox::question(
            this, QStringLiteral("Операция выполняется"), QStringLiteral("Отменить операцию и закрыть окно?"),
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
        if (answer != QMessageBox::Yes)
            return;
    }
    m_closing = true;
    m_local->cancelListing();
    m_remote->cancelListing();
    // Закрытие сеанса ядра отменяет операцию, подключение и терминал.
    closeCoreSession();
    QDialog::done(result);
    // done() окна с WA_DeleteOnClose его только скрывает (поведение Qt 6.3+): удаление - здесь.
    if (testAttribute(Qt::WA_DeleteOnClose))
        deleteLater();
}

} // namespace dno
