#include "ui/main/mainwindow.h"
#include "protocol/configfile.h"
#include "ui/common/clientsettings.h"
#include "protocol/paths.h"
#include "core/sessionuser.h"
#include "ui/settings/migrationdialog.h"
#include "ui/main/localrunner.h"

#include <QCoreApplication>
#include <QProcess>
#include <QTimer>

#include "protocol/paths.h"
#include "protocol/protocol.h"
#include "ui/common/credentialselector.h"
#include "ui/common/importwarnings.h"
#include "ui/commands/codehighlight.h"
#include "ui/commands/commandeditor.h"
#include "ui/commands/commandimport.h"
#include "ui/commands/commandtask.h"
#include "ui/settings/configdialog.h"
#include "ui/settings/coresettings.h"
#include "ui/settings/storagetabs.h"
#include "ui/commands/customcommand.h"
#include "ui/main/customtoolbar.h"
#include "ui/common/coredata.h"
#include "ui/hosts/deviceeditdialog.h"
#include "ui/hosts/hostagenttab.h"
#include "ui/main/devicelist.h"
#include "ui/main/devicetree.h"
#include "ui/main/hostfeatures.h"
#include "ui/setup/setupwizard.h"
#include "ui/sftp/sftpdialog.h"
#include "ui/main/terminallauncher.h"
#include "ui/hosts/deviceinfo.h"
#include "ui/hosts/polkiteditor.h"
#include "ui/hosts/kdeconfig.h"
#include "ui/hosts/remoterecording.h"
#include "ui/tools/pinger.h"
#include "ui/cameras/cameras.h"
#include "ui/tools/topologymap.h"
#include "ui/tools/resourcemonitor.h"
#include "ui/settings/webserverdialog.h"
#include "ui/cameras/ffmpegdialog.h"
#include "ui/cameras/camerasettings.h"
#include "ui/tools/diagnostics.h"
#include "ui/tools/clonewizard.h"
#include "ui/tools/disktools.h"
#include "ui/tools/snapshots.h"
#include "ui/main/hostinfo.h"
#include "ui/settings/nodesettings.h"
#include "ui/settings/agentsdialog.h"
#include "ui/about/aboutdialog.h"
#include "ui/common/icons.h"
#include "ui/scanner/ipscanner.h"
#include "ui/hosts/iprangedialog.h"
#include "ui/main/jobcontroller.h"
#include "ui/commands/paramsdialog.h"
#include "ui/common/pending.h"
#include "ui/main/resultdialog.h"
#include "ui/main/resulttable.h"
#include "ui/scanner/scannerduplicates.h"
#include "ui/commands/scriptdialogs.h"
#include "ui/commands/scripteditor.h"
#include "ui/hosts/sshkeysdialog.h"
#include "ui/common/statusbar.h"
#include "ui/commands/taskcombo.h"
#include "ui/main/thumbnails.h"
#include "ui/settings/thumbnailsettings.h"
#include "ui/settings/vncsettings.h"
#include "ui/settings/veyonsettings.h"
#include "ui/vnc/vncviewer.h"
#include "ui/main/toolbars.h"
#include "ui/main/tray.h"

#include <QAbstractButton>
#include <QAction>
#include <QApplication>
#include <QCloseEvent>
#include <QComboBox>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFrame>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLineEdit>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QRandomGenerator>
#include <QSaveFile>
#include <QScreen>
#include <QSplitter>
#include <QToolButton>
#include <QUrl>
#include <QVBoxLayout>

namespace dno {

namespace {

// Плоские кнопки-значки (обычные и с меню).
const char *FlatToolButtonQss =
    "QToolButton { padding: 0; margin: 0; border: 1px solid transparent; "
    "border-radius: 4px; background: transparent; }"
    "QToolButton:hover { background: palette(midlight); border: 1px solid palette(mid); }"
    "QToolButton:pressed { background: palette(midlight); border: 1px solid palette(highlight); }"
    "QToolButton:checked { background: palette(midlight); border: 1px solid palette(highlight); }"
    "QToolButton:disabled { background: transparent; border: 1px solid transparent; }";

const char *FlatMenuToolButtonQss =
    "QToolButton[popupMode=\"1\"] { padding-right: 18px; }"
    "QToolButton::menu-button { width: 18px; border: none; "
    "border-left: 1px solid transparent; "
    "border-top-right-radius: 4px; border-bottom-right-radius: 4px; }"
    "QToolButton::menu-button:hover { border-left: 1px solid palette(mid); "
    "background: palette(mid); }";

QString pluralHosts(int n)
{
    const int mod10 = n % 10, mod100 = n % 100;
    if (mod10 == 1 && mod100 != 11)
        return QStringLiteral("хост");
    if (mod10 >= 2 && mod10 <= 4 && (mod100 < 10 || mod100 >= 20))
        return QStringLiteral("хоста");
    return QStringLiteral("хостов");
}

QAction *makeAction(const QString &iconKey, const QString &text, QObject *parent, bool toggle = false)
{
    auto *action = new QAction(toggle ? icons::toggleIcon(iconKey) : icons::icon(iconKey), text, parent);
    action->setCheckable(toggle);
    // По этим свойствам refreshIcons() перерисовывает иконку при смене темы иконок.
    action->setProperty("dnoIconKey", iconKey);
    action->setProperty("dnoToggle", toggle);
    return action;
}

QFrame *toolbarSeparator()
{
    auto *sep = new QFrame;
    sep->setFrameShape(QFrame::VLine);
    sep->setFixedWidth(1);
    sep->setStyleSheet(QStringLiteral("color: palette(mid);"));
    return sep;
}

} // namespace

UiSettings readUiSettings()
{
    UiSettings ui;
    // Внешний вид хранится у пользователя (config.conf, [ui.settings]) при любом месте хранения данных и
    // применяется до подключения к ядру; сбор сведений при пинге (поля подписи из сведений) - тоже выбор
    // пользователя, а не каталога данных.
    const ClientSettings client;
    ui.theme = client.string(QStringLiteral("theme"));
    ui.iconTheme = client.string(QStringLiteral("icon_theme"));
    ui.kaomojiEnabled = client.boolean(QStringLiteral("kaomoji_enabled"), true);
    ui.expand = client.boolean(QStringLiteral("expand"), false);
    const QStringList enabled = client.stringList(QStringLiteral("host_captions"));
    QStringList sequence = client.stringList(QStringLiteral("host_caption_order"));
    const bool query = client.boolean(QStringLiteral("query_info_on_ping"), false);
    QStringList fields;
    if (sequence.isEmpty())
        sequence = {QStringLiteral("name"), QStringLiteral("host"), QStringLiteral("hostname"), QStringLiteral("user")};
    for (const QString &key : sequence) {
        if (enabled.contains(key) && (key == QLatin1String("name") || key == QLatin1String("host") ||
                                      (query && hostinfo::isCollectedCaptionField(key))))
            fields.append(key);
    }
    if (!fields.isEmpty())
        ui.hostCaptions = fields;
    return ui;
}

MainWindow::MainWindow(CoreConnection *connection, const UiSettings &settings, QWidget *parent)
    : QWidget(parent), m_connection(connection), m_data(new CoreData(connection, this)), m_settings(settings),
      m_customPanels(std::make_unique<QList<CustomToolbarPanel>>())
{
    // Локальные команды задач, которые ядро-служба передаёт этому клиенту.
    new LocalRunner(connection, this);
    setWindowTitle(QStringLiteral("Deploy, Navigate, Operate v%1").arg(QStringLiteral(DNO_CLIENT_VERSION)));
    // Подсветка языков редактора кода, кроме Bash, размечается ядром.
    CoreSyntaxHighlighter::setConnection(connection);

    auto *treeFrame = new QFrame;
    treeFrame->setFrameShape(QFrame::NoFrame);
    auto *treeLayout = new QVBoxLayout(treeFrame);
    treeLayout->setContentsMargins(2, 2, 2, 2);
    treeLayout->setSpacing(4);

    auto *rightFrame = new QFrame;
    rightFrame->setFrameShape(QFrame::NoFrame);
    auto *rightLayout = new QVBoxLayout(rightFrame);
    rightLayout->setContentsMargins(2, 2, 2, 2);
    rightLayout->setSpacing(4);

    setupMenu();
    setupTree(treeFrame);
    setupCommandPanel(rightFrame);
    QFrame *listFrame = setupList();
    m_rightSplitter = new QSplitter(Qt::Vertical);
    m_rightSplitter->addWidget(listFrame);
    rightLayout->addWidget(m_rightSplitter);
    setupResultTable();

    m_splitter = new QSplitter(Qt::Horizontal);
    m_splitter->setHandleWidth(4);
    m_splitter->setChildrenCollapsible(false);
    m_splitter->addWidget(treeFrame);
    m_splitter->addWidget(rightFrame);
    m_splitter->setStretchFactor(1, 1);
    m_splitter->setSizes({306, 768});

    auto *mainLayout = new QVBoxLayout(this);
    mainLayout->setContentsMargins(8, 0, 4, 4);
    mainLayout->setSpacing(0);
    mainLayout->addWidget(m_menuBar);
    mainLayout->addWidget(m_splitter, 1);
    m_status = new StatusBarFrame;
    m_status->setKaomojiEnabled(m_settings.kaomojiEnabled);
    mainLayout->addWidget(m_status);

    m_tray = new TrayController(this, this);
    connect(m_tray, &TrayController::quitRequested, this, &MainWindow::quitApplication);
    connect(m_tray, &TrayController::camerasRequested, this, [this] { openCameras(); });

    // Задания на хостах (события ядра job.*).
    m_jobs = new JobController(m_connection, this);
    connect(m_jobs, &JobController::deviceStarted, m_results, &CommandResultTable::setExecuting);
    connect(m_jobs, &JobController::progress, m_results, &CommandResultTable::updateProgress);
    connect(m_jobs, &JobController::resultReady, m_results, &CommandResultTable::setResult);
    connect(m_jobs, &JobController::inputWaitChanged, m_results, &CommandResultTable::setInputWaitChanged);
    connect(m_jobs, &JobController::finished, this, &MainWindow::onJobFinished);
    connect(m_list, &DeviceListView::taskRequested, this, &MainWindow::onTaskFromList);
    connect(m_list, &DeviceListView::customCommandRequested, this, &MainWindow::showCustomCommandDialog);
    connect(m_list, &DeviceListView::vncRequested, this, &MainWindow::handleVncAction);
    connect(m_list, &DeviceListView::terminalRequested, this, &MainWindow::openTerminal);
    connect(m_list, &DeviceListView::sftpRequested, this, [this](const QString &iid) { openSftp(iid); });
    connect(m_list, &DeviceListView::deviceInfoRequested, this, &MainWindow::openDeviceInfo);
    connect(m_list, &DeviceListView::hostDoubleClicked, this, &MainWindow::openDeviceInfo);
    connect(m_list, &DeviceListView::polkitRequested, this, [this](const QString &iid) { openPolkitEditor(iid); });
    connect(m_list, &DeviceListView::kdeRequested, this, [this](const QString &iid) { openKdeConfig(iid); });
    connect(m_list, &DeviceListView::recordingRequested, this, [this](const QString &iid) { openRemoteRecording(iid); });
    m_features = new FeatureRunner(m_connection,
                                   [this](const QString &text, const QString &state, const QString &hint, const QString &mood) {
                                       m_status->setStatus(text, state, hint, mood);
                                   },
                                   this);
    connect(m_list, &DeviceListView::featureRequested, this,
            [this](const QString &iid, const QString &token) { runHostFeature(token, {iid}, true); });
    connect(m_list, &DeviceListView::veyonAccessRequested, this, &MainWindow::openVeyonAccess);
    // Панель Veyon работает со всем списком (= отмеченными в дереве хостами).
    connect(m_veyonToolbar, &FeatureToolbar::featureTriggered, this,
            [this](const QString &token) { runHostFeature(token, m_list->allIids(), false); });
    // Панель «Управление» - тоже весь список, групповое меню - выделенные хосты.
    connect(m_controlToolbar, &FeatureToolbar::featureTriggered, this,
            [this](const QString &token) { runHostFeature(token, m_list->allIids(), false); });
    connect(m_list, &DeviceListView::groupFeatureRequested, this,
            [this](const QStringList &iids, const QString &token) { runHostFeature(token, iids, false); });
    // Состояние Veyon: раз в 60 с, при включённых миниатюрах - раз в 10 с.
    m_veyonStatusTimer.setInterval(60000);
    connect(&m_veyonStatusTimer, &QTimer::timeout, this, &MainWindow::refreshVeyonStatus);
    m_veyonStatusTimer.start();

    m_reloadTimer.setSingleShot(true);
    connect(&m_reloadTimer, &QTimer::timeout, this, &MainWindow::reload);

    connect(m_connection, &CoreConnection::stateChanged, this, &MainWindow::onState);
    connect(m_connection, &CoreConnection::stateChanged, this, [this] {
        if (m_connection->isConnected())
            syncUserKeys(m_connection);
    });
    connect(m_connection, &CoreConnection::notice, this,
            [this](const QString &text) { showStatus(QStringLiteral("⚠ %1").arg(text), QStringLiteral("error")); });
    connect(m_connection, &CoreConnection::resyncRequired, this, &MainWindow::reload);
    connect(m_connection, &CoreConnection::resyncRequired, this, [this] {
        loadCommands(!m_commandsLoaded);
        loadCustomToolbars();
        loadThumbnailSettings();
        m_jobs->resync();
    });
    connect(m_connection, &CoreConnection::streamOpened, this, &MainWindow::pushSubscription);
    // Подписка ядра живёт с потоком событий: новый поток - заново.
    connect(m_connection, &CoreConnection::streamOpened, this, [this] {
        m_hostInfoSent.reset();
        pushHostInfoSubscription();
    });
    connect(m_connection, &CoreConnection::streamOpened, this, &MainWindow::refreshVeyonStatus);
    // Видимость нод ядро помнит по потоку событий клиента: новый поток - заново.
    connect(m_connection, &CoreConnection::streamOpened, this, &MainWindow::sendNodesVisibility);
    // Живой вывод не досылается после обрыва: состояние задания перечитывается.
    connect(m_connection, &CoreConnection::streamOpened, m_jobs, &JobController::resync);
    connect(m_connection, &CoreConnection::eventReceived, this, &MainWindow::onEvent);
    connect(m_data, &CoreData::settingsChanged, this, &MainWindow::applyCoreSettings);

    // Окно 1000x800 по центру экрана при каждом запуске.
    resize(1000, 800);
    if (QScreen *screen = QApplication::primaryScreen()) {
        const QRect area = screen->availableGeometry();
        move(area.x() + (area.width() - width()) / 2, area.y() + (area.height() - height()) / 2);
    }
    restoreViewState();
    onState(m_connection->state(), m_connection->stateText());
}

MainWindow::~MainWindow() = default;

// --- Меню ------------------------------------------------------------------------------------

void MainWindow::setupMenu()
{
    m_menuBar = new QMenuBar(this);
    m_menuBar->setNativeMenuBar(false);
    auto addMenu = [](QMenu *parent, const QString &iconKey, const QString &title) {
        QMenu *menu = parent->addMenu(icons::icon(iconKey), title);
        menu->menuAction()->setProperty("dnoIconKey", iconKey);
        menu->setToolTipsVisible(true);
        return menu;
    };
    auto add = [this](QMenu *menu, const QString &iconKey, const QString &text, const char *stage = nullptr,
                      const QKeySequence &shortcut = {}) {
        QAction *action = makeAction(iconKey, text, this);
        if (!shortcut.isEmpty())
            action->setShortcut(shortcut);
        if (stage)
            markPending(action, stage);
        menu->addAction(action);
        addAction(action);
        return action;
    };

    QMenu *file = m_menuBar->addMenu(QStringLiteral("📁 Файл"));
    file->setToolTipsVisible(true);
    QMenu *hosts = addMenu(file, QStringLiteral("menu_hosts"), QStringLiteral("Хосты"));
    connect(add(hosts, QStringLiteral("menu_import_host"), QStringLiteral("Импортировать список…"), nullptr,
                QKeySequence(QStringLiteral("Ctrl+O"))),
            &QAction::triggered, this, &MainWindow::importHostList);
    connect(add(hosts, QStringLiteral("menu_import_classroom"), QStringLiteral("Импортировать из comp-cab-setup…")),
            &QAction::triggered, this, &MainWindow::importCompCab);
    connect(add(hosts, QStringLiteral("menu_export_host"), QStringLiteral("Экспортировать список…")),
            &QAction::triggered, this, &MainWindow::exportHostList);
    hosts->addSeparator();
    QAction *saveHosts = add(hosts, QStringLiteral("menu_save"), QStringLiteral("Сохранить список"), nullptr,
                             QKeySequence(QStringLiteral("Ctrl+S")));
    // Ядро сохраняет каждое изменение сразу; пункт записывает текущее дерево ещё раз.
    connect(saveHosts, &QAction::triggered, this, [this] {
        saveTree([this] {
            showStatus(QStringLiteral("✅ Дерево сохранено"), QStringLiteral("ok"));
        });
    });
    file->addSeparator();
    QMenu *tasks = addMenu(file, QStringLiteral("menu_commands"), QStringLiteral("Задачи"));
    connect(add(tasks, QStringLiteral("menu_import"), QStringLiteral("Импортировать задачи…")), &QAction::triggered, this,
            &MainWindow::importCommandsFromFile);
    connect(add(tasks, QStringLiteral("menu_import"), QStringLiteral("Импортировать задачи с сервера…")),
            &QAction::triggered, this, &MainWindow::importCommandsFromServer);
    connect(add(tasks, QStringLiteral("menu_export"), QStringLiteral("Экспортировать задачи…")), &QAction::triggered, this,
            [this] { exportCommands(); });
    tasks->addSeparator();
    connect(add(tasks, QStringLiteral("menu_save"), QStringLiteral("Сохранить задачи")), &QAction::triggered, this,
            &MainWindow::saveCommands);
    file->addSeparator();
    QAction *exit = add(file, QStringLiteral("menu_exit"), QStringLiteral("Выход"), nullptr, QKeySequence(QStringLiteral("Ctrl+Q")));
    connect(exit, &QAction::triggered, this, &MainWindow::quitApplication);

    QMenu *settings = m_menuBar->addMenu(QStringLiteral("⚙️ Настройки"));
    settings->setToolTipsVisible(true);
    QMenu *connectionMenu = addMenu(settings, QStringLiteral("menu_credentials"), QStringLiteral("Подключение"));
    connect(add(connectionMenu, QStringLiteral("menu_credentials"), QStringLiteral("Данные для входа")),
            &QAction::triggered, this, &MainWindow::showCredentials);
    connect(add(connectionMenu, QStringLiteral("key_exists"), QStringLiteral("Управление SSH ключами")),
            &QAction::triggered, this, &MainWindow::showSshKeys);
    connect(add(settings, QStringLiteral("toolbar_thumbnails"), QStringLiteral("Миниатюры экранов")), &QAction::triggered,
            this, &MainWindow::showThumbnailSettings);
    QMenu *remote = addMenu(settings, QStringLiteral("menu_veyon"), QStringLiteral("Удалённое управление"));
    connect(add(remote, QStringLiteral("menu_veyon"), QStringLiteral("Настройки Veyon")), &QAction::triggered, this,
            &MainWindow::showVeyonSettings);
    connect(add(remote, QStringLiteral("menu_vnc"), QStringLiteral("Настройки VNC")), &QAction::triggered, this,
            &MainWindow::showVncSettings);
    connect(add(remote, QStringLiteral("menu_terminal"), QStringLiteral("Веб-сервер управления")), &QAction::triggered, this,
            [this] { openWebServer(); });
    QMenu *data = addMenu(settings, QStringLiteral("menu_commands"), QStringLiteral("Данные"));
    connect(add(data, QStringLiteral("menu_nodes"), QStringLiteral("Ноды")), &QAction::triggered, this,
            [this] { openNodeSettings(); });
    connect(add(data, QStringLiteral("menu_hosts"), QStringLiteral("Агенты хостов")), &QAction::triggered, this,
            [this] { openAgents(); });
    connect(add(data, QStringLiteral("command"), QStringLiteral("Редактировать задачи"), nullptr,
                QKeySequence(QStringLiteral("Ctrl+E"))),
            &QAction::triggered, this, &MainWindow::showCommandEditor);
    settings->addSeparator();
    connect(add(settings, QStringLiteral("menu_settings"), QStringLiteral("Ядро…")), &QAction::triggered, this,
            [this] { showCoreSettings(); });
    connect(add(settings, QStringLiteral("menu_settings"), QStringLiteral("Конфигурация")), &QAction::triggered, this,
            &MainWindow::showConfig);

    QMenu *view = m_menuBar->addMenu(QStringLiteral("👁️ Вид"));
    view->setToolTipsVisible(true);
    QMenu *panels = addMenu(view, QStringLiteral("menu_list_toolbar"), QStringLiteral("Панели"));
    m_panelsMenu = panels;
    m_viewToolbarAction = panels->addAction(QStringLiteral("Вид"));
    m_veyonToolbarAction = panels->addAction(QStringLiteral("Veyon"));
    m_controlToolbarAction = panels->addAction(QStringLiteral("Управление"));
    for (QAction *action : {m_viewToolbarAction, m_veyonToolbarAction, m_controlToolbarAction}) {
        action->setCheckable(true);
        action->setChecked(true);
        connect(action, &QAction::toggled, this, [this] {
            applyToolbarVisibility();
            saveViewState();
        });
    }
    // Дальше свои панели (перед «Настроить панели...») и их настройка.
    panels->addSeparator();
    m_customPanelsSep = panels->addSeparator();
    m_customizePanelsAction = add(panels, QStringLiteral("menu_settings"), QStringLiteral("Настроить панели..."));
    connect(m_customizePanelsAction, &QAction::triggered, this, &MainWindow::showCustomToolbarsDialog);
    view->addSeparator();
    m_resultsAction = makeAction(QStringLiteral("menu_results"), QStringLiteral("Результаты выполнения"), this, true);
    m_resultsAction->setChecked(true);
    view->addAction(m_resultsAction);
    connect(m_resultsAction, &QAction::toggled, this, [this](bool on) {
        m_resultFrame->setVisible(on);
        saveViewState();
    });

    QMenu *tools = m_menuBar->addMenu(QStringLiteral("🔧 Инструменты"));
    tools->setToolTipsVisible(true);
    connect(add(tools, QStringLiteral("menu_scanner"), QStringLiteral("Сканер хостов")), &QAction::triggered, this,
            &MainWindow::showScannerDialog);
    connect(add(tools, QStringLiteral("menu_ping"), QStringLiteral("Пингер")), &QAction::triggered, this,
            [this] { openPinger(); });
    connect(add(tools, QStringLiteral("menu_recording"), QStringLiteral("Камеры ЕЦХД")), &QAction::triggered, this,
            [this] { openCameras(); });
    connect(add(tools, QStringLiteral("menu_topology"), QStringLiteral("Карта сети")), &QAction::triggered, this,
            [this] { openTopology(); });
    connect(add(tools, QStringLiteral("menu_archive"), QStringLiteral("Диски и резервные копии")), &QAction::triggered, this,
            [this] { openDiskTools(); });

    QMenu *help = m_menuBar->addMenu(QStringLiteral("❓ Помощь"));
    help->setToolTipsVisible(true);
    QMenu *helpTools = addMenu(help, QStringLiteral("menu_tools"), QStringLiteral("Инструменты"));
    connect(add(helpTools, QStringLiteral("menu_tools"), QStringLiteral("Мастер настройки")), &QAction::triggered, this,
            &MainWindow::showSetupWizard);
    connect(add(helpTools, QStringLiteral("menu_diagnostics"), QStringLiteral("Диагностика")), &QAction::triggered, this,
            [this] { openDiagnostics(); });
    connect(add(helpTools, QStringLiteral("menu_video_editor"), QStringLiteral("FFmpeg")), &QAction::triggered, this,
            [this] { openFFmpeg(); });
    // Окно «Миграция» в меню скрыто: перенос данных dno-tool - первый шаг мастера настройки.
    helpTools->addSeparator();
    connect(add(helpTools, QStringLiteral("menu_monitoring"), QStringLiteral("Мониторинг ресурсов")), &QAction::triggered,
            this, [this] { openResourceMonitor(); });
    help->addSeparator();
    connect(add(help, QStringLiteral("menu_info"), QStringLiteral("О программе")), &QAction::triggered, this,
            [this] { openAbout(); });
}

QList<QAction *> MainWindow::menuActions() const
{
    QList<QAction *> result;
    std::function<void(QMenu *)> walk = [&](QMenu *menu) {
        for (QAction *action : menu->actions()) {
            if (action->isSeparator())
                continue;
            result.append(action);
            if (action->menu())
                walk(action->menu());
        }
    };
    for (QAction *top : m_menuBar->actions()) {
        result.append(top);
        if (top->menu())
            walk(top->menu());
    }
    return result;
}

// --- Дерево ----------------------------------------------------------------------------------

void MainWindow::setupTree(QFrame *frame)
{
    m_tree = new DeviceTreeView;
    m_treeToolbar = new DeviceTreeToolbar;
    frame->layout()->addWidget(m_treeToolbar);

    m_filter = new QLineEdit;
    m_filter->setPlaceholderText(QStringLiteral("Фильтр по имени или адресу…"));
    m_filter->setClearButtonEnabled(true);
    m_filter->setFixedHeight(26);
    m_filter->setToolTip(QStringLiteral("Временный фильтр: показывать только совпадающие хосты"));
    m_filterTimer.setSingleShot(true);
    m_filterTimer.setInterval(200);
    connect(&m_filterTimer, &QTimer::timeout, this, [this] { m_tree->applyFilter(m_filter->text()); });
    connect(m_filter, &QLineEdit::textChanged, this, [this] { m_filterTimer.start(); });
    frame->layout()->addWidget(m_filter);
    frame->layout()->addWidget(m_tree);

    connect(m_treeToolbar->addFolder, &QAction::triggered, m_tree, &DeviceTreeView::addFolderToCurrent);
    connect(m_treeToolbar->addDevice, &QAction::triggered, this, [this] {
        const QModelIndex index = m_tree->currentIndex();
        QStandardItem *item = m_tree->treeModel()->itemFromIndex(index);
        QStringList folder;
        if (item)
            folder = item->data(DeviceTreeView::KindRole).toString() == QLatin1String("folder")
                         ? m_tree->pathOf(item)
                         : m_tree->pathOf(item->parent());
        addDevice(folder);
    });
    connect(m_treeToolbar->addRange, &QAction::triggered, this, [this] {
        QStandardItem *item = m_tree->treeModel()->itemFromIndex(m_tree->currentIndex());
        QStringList folder;
        if (item)
            folder = item->data(DeviceTreeView::KindRole).toString() == QLatin1String("folder") ? m_tree->pathOf(item)
                                                                                                : m_tree->pathOf(item->parent());
        addIpRange(folder);
    });
    connect(m_tree, &DeviceTreeView::addRangeRequested, this, &MainWindow::addIpRange);
    connect(m_treeToolbar->sort, &QAction::triggered, m_tree, &DeviceTreeView::sortCurrentGroup);
    connect(m_treeToolbar->expandAll, &QAction::triggered, m_tree, &QTreeView::expandAll);
    connect(m_treeToolbar->collapseAll, &QAction::triggered, m_tree, &QTreeView::collapseAll);
    // Ноды первым уровнем: состояние переключателя - до первой загрузки дерева, от него
    // зависит, лежат ли локальные хосты в секции «Эта машина». По умолчанию секции нод скрыты.
    {
        const bool showNodes =
            m_viewState.get(QStringLiteral("main_window"), QStringLiteral("tree_show_nodes"), false).toBool();
        const QSignalBlocker blocker(m_treeToolbar->nodes);
        m_treeToolbar->nodes->setChecked(showNodes);
        m_tree->setShowNodes(showNodes);
    }
    connect(m_treeToolbar->nodes, &QAction::toggled, this, &MainWindow::setShowNodes);
    connect(m_tree, &DeviceTreeView::nodeRefreshRequested, this, [this](const QString &node) {
        if (node == QLatin1String("local"))
            reload();
        else
            reloadNodeHosts();
    });
    connect(m_tree, &DeviceTreeView::nodeHideRequested, this, &MainWindow::hideNode);
    connect(m_tree, &DeviceTreeView::nodeRemoveRequested, this, &MainWindow::removeNode);
    connect(m_tree, &DeviceTreeView::nodeHostEditRequested, this, &MainWindow::editNodeHost);
    connect(m_tree, &DeviceTreeView::nodeHostDeleteRequested, this, &MainWindow::deleteNodeHost);
    m_nodesTimer.setSingleShot(true);
    connect(&m_nodesTimer, &QTimer::timeout, this, &MainWindow::reloadNodeHosts);

    connect(m_tree, &DeviceTreeView::checkedChanged, this, &MainWindow::onCheckedChanged);
    connect(m_tree, &DeviceTreeView::treeEdited, this, [this] { saveTree(); });
    connect(m_tree, &DeviceTreeView::editHostRequested, this, &MainWindow::editHost);
    connect(m_tree, &DeviceTreeView::addDeviceRequested, this, &MainWindow::addDevice);
    connect(m_tree, &QTreeView::expanded, this, [this] { saveViewState(); });
    connect(m_tree, &QTreeView::collapsed, this, [this] { saveViewState(); });
}

// --- Панель команд ---------------------------------------------------------------------------

void MainWindow::setupCommandPanel(QFrame *frame)
{
    auto *panel = new QFrame;
    panel->setFrameShape(QFrame::NoFrame);
    auto *layout = new QHBoxLayout(panel);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(4);

    m_taskCombo = new TaskComboBox;
    layout->addWidget(m_taskCombo, 1);

    m_executeButton = new QToolButton(panel);
    m_executeButton->setText(QStringLiteral("Выполнить"));
    m_executeButton->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    m_executeButton->setAutoRaise(true);
    m_executeButton->setStyleSheet(QLatin1String(FlatToolButtonQss) + QLatin1String(FlatMenuToolButtonQss));
    m_executeButton->setIcon(icons::icon(QStringLiteral("result_executing")));
    m_executeButton->setProperty("dnoIconKey", QStringLiteral("result_executing"));
    m_executeButton->setIconSize(QSize(32, 32));
    m_executeButton->setFixedHeight(32);
    m_executeButton->setToolTip(QStringLiteral("Выполнить выбранную задачу на отмеченных хостах.\n"
                                               "Стрелка справа - другие способы запуска, например своя команда."));
    auto *executeMenu = new QMenu(this);
    executeMenu->setToolTipsVisible(true);
    QAction *custom = executeMenu->addAction(icons::icon(QStringLiteral("command")), QStringLiteral("Своя команда…"));
    m_customCommandAction = custom;
    connect(custom, &QAction::triggered, this, [this] { showCustomCommandDialog(m_list->allIids()); });
    custom->setProperty("dnoIconKey", QStringLiteral("command"));
    custom->setToolTip(QStringLiteral("Выполнить произвольный скрипт на отмеченных хостах, не добавляя его в задачи"));
    m_executeButton->setMenu(executeMenu);
    m_executeButton->setPopupMode(QToolButton::MenuButtonPopup);

    m_infoButton = new QToolButton(panel);
    m_infoButton->setToolButtonStyle(Qt::ToolButtonIconOnly);
    m_infoButton->setAutoRaise(true);
    m_infoButton->setStyleSheet(QLatin1String(FlatToolButtonQss));
    m_infoButton->setIcon(icons::icon(QStringLiteral("menu_info")));
    m_infoButton->setProperty("dnoIconKey", QStringLiteral("menu_info"));
    m_infoButton->setToolTip(QStringLiteral("Информация о задаче"));
    m_infoButton->setIconSize(QSize(32, 32));
    m_infoButton->setFixedSize(32, 32);

    m_abortButton = new QToolButton(panel);
    m_abortButton->setText(QStringLiteral("Отменить"));
    m_abortButton->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    m_abortButton->setAutoRaise(true);
    m_abortButton->setStyleSheet(QLatin1String(FlatToolButtonQss));
    m_abortButton->setIcon(icons::icon(QStringLiteral("menu_abort")));
    m_abortButton->setProperty("dnoIconKey", QStringLiteral("menu_abort"));
    m_abortButton->setIconSize(QSize(32, 32));
    m_abortButton->setFixedHeight(32);
    const int swapWidth = qMax(m_executeButton->sizeHint().width(), m_abortButton->sizeHint().width());
    m_executeButton->setMinimumWidth(swapWidth);
    m_abortButton->setMinimumWidth(swapWidth);
    m_abortButton->setEnabled(false);
    m_abortButton->setVisible(false);
    connect(m_infoButton, &QToolButton::clicked, this, &MainWindow::showTaskInfo);
    connect(m_executeButton, &QToolButton::clicked, this, &MainWindow::onExecuteClicked);
    connect(m_abortButton, &QToolButton::clicked, this, &MainWindow::onCommandAbortClicked);

    layout->addWidget(m_infoButton);
    layout->addWidget(m_abortButton);
    layout->addWidget(m_executeButton);
    frame->layout()->addWidget(panel);
}

// --- Список и тулбары над ним ----------------------------------------------------------------

QFrame *MainWindow::setupList()
{
    auto *listFrame = new QFrame;
    listFrame->setFrameShape(QFrame::NoFrame);
    auto *listLayout = new QVBoxLayout(listFrame);
    listLayout->setContentsMargins(0, 0, 0, 2);
    listLayout->setSpacing(0);

    auto *toolbars = new QFrame;
    toolbars->setFrameShape(QFrame::NoFrame);
    auto *tbLayout = new QHBoxLayout(toolbars);
    tbLayout->setContentsMargins(0, 0, 0, 0);
    tbLayout->setSpacing(8);
    m_viewToolbar = new ViewToolbar;
    m_veyonToolbar = createVeyonToolbar();
    m_controlToolbar = createControlToolbar();
    m_veyonLeftSep = toolbarSeparator();
    m_veyonRightSep = toolbarSeparator();
    tbLayout->addWidget(m_viewToolbar);
    tbLayout->addWidget(m_veyonLeftSep);
    tbLayout->addWidget(m_veyonToolbar);
    tbLayout->addWidget(m_veyonRightSep);
    tbLayout->addWidget(m_controlToolbar);
    tbLayout->addStretch(1);
    listLayout->addWidget(toolbars);

    auto *customToolbars = new QFrame;  // свои панели
    m_customToolbarsContainer = customToolbars;
    customToolbars->setFrameShape(QFrame::NoFrame);
    auto *customLayout = new QVBoxLayout(customToolbars);
    customLayout->setContentsMargins(0, 2, 0, 0);
    customLayout->setSpacing(2);
    // Без видимых панелей контейнер скрыт,
    // иначе его верхнее поле сдвигает список на 2 px.
    customToolbars->setVisible(false);
    listLayout->addWidget(customToolbars);

    m_list = new DeviceListView;
    m_list->setCaptionFields(m_settings.hostCaptions);
    listLayout->addWidget(m_list);

    // Сведения о хостах: подписи, подсказка, строка пользователя окна VNC.
    m_hostInfo = new HostInfoStore(m_connection, this);
    m_list->setHostInfo(m_hostInfo);
    connect(m_connection, &CoreConnection::streamOpened, m_hostInfo, &HostInfoStore::reload);
    {
        // Выбор полей подсказки хранится в профиле пользователя (до выбора - набор по умолчанию).
        syncTooltipMenu();
        for (QAction *action : m_viewToolbar->hostInfoMenu->actions()) {
            if (!action->isSeparator())
                connect(action, &QAction::toggled, this, &MainWindow::onTooltipFieldsChanged);
        }
    }
    applyHostInfoSetting();

    connect(m_viewToolbar->onlineOnly, &QAction::toggled, this, [this](bool on) {
        m_list->setOnlineOnly(on);
        saveViewState();
    });
    connect(m_viewToolbar, &ViewToolbar::iconSizeChanged, this, [this](int size) {
        m_list->setIconSize(size);
        saveViewState();
        pushThumbnailSubscription();
    });
    connect(m_viewToolbar->thumbnails, &QAction::toggled, this, [this](bool on) {
        m_list->setThumbnailMode(on);
        m_viewState.set(QStringLiteral("device_list_view"), QStringLiteral("thumbnail_mode"), on);
        pushThumbnailSubscription();
        m_veyonStatusTimer.setInterval(on ? 10000 : 60000);
    });
    connect(m_viewToolbar->thumbnailStyle, &QAction::toggled, this, [this](bool plain) {
        // Отмечено - одна картинка, снято - в рамке монитора; стиль хранится в настройках.
        m_list->setThumbnailStyle(plain);
        m_connection->request(QByteArrayLiteral("PUT"), QStringLiteral("/thumbnails/settings"),
                              QJsonObject{{QStringLiteral("changes"),
                                           QJsonObject{{QStringLiteral("style"),
                                                        plain ? QStringLiteral("plain") : QStringLiteral("monitor")}}}},
                              {}, this, {});
    });
    return listFrame;
}

void MainWindow::setupResultTable()
{
    m_resultFrame = new QFrame;
    m_resultFrame->setFrameShape(QFrame::NoFrame);
    auto *layout = new QVBoxLayout(m_resultFrame);
    layout->setContentsMargins(0, 2, 0, 0);
    m_results = new CommandResultTable;
    m_results->setShowFullHostPath(
        m_viewState.get(QStringLiteral("main_window"), QStringLiteral("result_show_full_host_path"), false).toBool());
    connect(m_results, &CommandResultTable::fullHostPathChanged, this, [this](bool full) {
        m_viewState.set(QStringLiteral("main_window"), QStringLiteral("result_show_full_host_path"), full);
    });
    connect(m_results, &QAbstractItemView::doubleClicked, this,
            [this](const QModelIndex &index) { showResultDialog(index.row()); });
    layout->addWidget(m_results);
    m_rightSplitter->addWidget(m_resultFrame);
    m_rightSplitter->setStretchFactor(0, 1);
    m_rightSplitter->setStretchFactor(1, 1);
    m_rightSplitter->setSizes({50, 50});
}

void MainWindow::applyToolbarVisibility()
{
    m_viewToolbar->setVisible(m_viewToolbarAction->isChecked());
    // Veyon-тулбар: галка пользователя и доступный Veyon (галка сохраняется и без Veyon).
    const bool veyonVisible = m_veyonToolbarAction->isChecked() && m_veyonAvailable;
    m_veyonToolbar->setVisible(veyonVisible);
    m_controlToolbar->setVisible(m_controlToolbarAction->isChecked());
    m_veyonLeftSep->setVisible(veyonVisible && m_viewToolbarAction->isChecked());
    m_veyonRightSep->setVisible(veyonVisible && m_controlToolbarAction->isChecked());
}

// --- Сохранение вида -------------------------------------------------------------------------

void MainWindow::restoreViewState()
{
    const QString list = QStringLiteral("device_list_view");
    const auto boolValue = [this, &list](const char *key, bool fallback) {
        const QVariant value = m_viewState.get(list, QLatin1String(key), fallback);
        return value.isValid() ? value.toBool() : fallback;
    };
    const QSignalBlocker b1(m_viewToolbarAction), b2(m_veyonToolbarAction), b3(m_controlToolbarAction),
        b4(m_resultsAction), b5(m_viewToolbar->onlineOnly), b6(m_viewToolbar->thumbnails);
    m_viewToolbarAction->setChecked(boolValue("view_toolbar_visible", true));
    m_veyonToolbarAction->setChecked(boolValue("veyon_toolbar_visible", true));
    m_controlToolbarAction->setChecked(boolValue("control_toolbar_visible", true));
    m_resultsAction->setChecked(boolValue("result_table_visible", true));
    m_resultFrame->setVisible(m_resultsAction->isChecked());
    const bool onlineOnly = boolValue("online_only", false);
    m_viewToolbar->onlineOnly->setChecked(onlineOnly);
    m_list->setOnlineOnly(onlineOnly);
    const int size = m_viewState.get(list, QStringLiteral("icon_size"), 64).toInt();
    m_viewToolbar->setIconSizeValue(size > 0 ? size : 64);
    m_list->setIconSize(m_viewToolbar->iconSize());
    const bool thumbnailMode = boolValue("thumbnail_mode", false);
    m_viewToolbar->thumbnails->setChecked(thumbnailMode);
    m_list->setThumbnailMode(thumbnailMode);
    applyToolbarVisibility();
    // Сохранённые размеры сплиттеров.
    const QVariantList sizes = m_viewState.get(QStringLiteral("main_window"), QStringLiteral("splitter_sizes")).toList();
    if (sizes.size() == 2 && sizes.at(0).toInt() > 0 && sizes.at(1).toInt() > 0)
        m_splitter->setSizes({sizes.at(0).toInt(), sizes.at(1).toInt()});
}

void MainWindow::saveViewState()
{
    const QString list = QStringLiteral("device_list_view");
    m_viewState.set(list, QStringLiteral("view_toolbar_visible"), m_viewToolbarAction->isChecked());
    m_viewState.set(list, QStringLiteral("veyon_toolbar_visible"), m_veyonToolbarAction->isChecked());
    m_viewState.set(list, QStringLiteral("control_toolbar_visible"), m_controlToolbarAction->isChecked());
    m_viewState.set(list, QStringLiteral("result_table_visible"), m_resultsAction->isChecked());
    m_viewState.set(list, QStringLiteral("online_only"), m_viewToolbar->onlineOnly->isChecked());
    m_viewState.set(list, QStringLiteral("icon_size"), m_viewToolbar->iconSize());
    // Видимость своих панелей: панель -> bool.
    QVariantMap visibility;
    for (auto it = m_customToolbarActions.constBegin(); it != m_customToolbarActions.constEnd(); ++it)
        visibility.insert(it.key(), it.value()->isChecked());
    if (!visibility.isEmpty())
        m_viewState.set(list, QStringLiteral("custom_toolbars_visible"), visibility);
    if (!m_firstLoad)
        m_viewState.set(QStringLiteral("main_window"), QStringLiteral("tree_expanded"), m_tree->expandedPaths());
    m_viewState.set(QStringLiteral("main_window"), QStringLiteral("tree_show_nodes"), m_tree->showNodes());
    const QList<int> sizes = m_splitter->sizes();
    m_viewState.set(QStringLiteral("main_window"), QStringLiteral("splitter_sizes"),
                    QVariantList{sizes.value(0), sizes.value(1)});
}

// --- Данные ----------------------------------------------------------------------------------

void MainWindow::reload()
{
    if (m_reloadPending) {
        m_reloadTimer.start(100);
        return;
    }
    m_reloadPending = true;
    m_connection->get(QStringLiteral("/hosts"), this, [this](const ApiResult &result) { onHosts(result); });
}

void MainWindow::onHosts(const ApiResult &result)
{
    m_reloadPending = false;
    if (!result.ok) {
        showStatus(QStringLiteral("Не удалось получить список хостов: %1").arg(result.message), QStringLiteral("error"));
        return;
    }
    const QJsonObject data = result.object();
    m_revision = data.value(QStringLiteral("revision")).toInt();
    m_tree->loadSnapshot(data.value(QStringLiteral("tree")).toArray());
    if (m_firstLoad) {
        m_tree->setExpandedPaths(m_viewState.get(QStringLiteral("main_window"), QStringLiteral("tree_expanded")).toStringList());
        m_firstLoad = false;
        // Первый запуск: нет ни списка хостов, ни задач - окно переноса (если есть файлы dno-tool)
        // или мастер настройки.
        if (m_settings.firstRunWizard)
            showFirstRunWizard();
    }
    if (!m_filter->text().isEmpty())
        m_tree->applyFilter(m_filter->text());
    if (m_uncheckOnReload) {
        m_uncheckOnReload = false;
        m_tree->setAllChecked(false);
    }
    onCheckedChanged();
    m_connection->get(QStringLiteral("/status"), this, [this](const ApiResult &status) {
        if (!status.ok)
            return;
        for (const QJsonValue &value : status.object().value(QStringLiteral("items")).toArray()) {
            const QJsonObject item = value.toObject();
            const QJsonValue online = item.value(QStringLiteral("online"));
            if (online.isBool())
                m_statuses.insert(item.value(QStringLiteral("iid")).toString(), online.toBool());
        }
        m_tree->setStatuses(m_statuses);
        m_list->setStatuses(m_statuses);
    });
}

void MainWindow::onCheckedChanged()
{
    m_list->setHosts(m_tree->checkedHosts());
    m_list->setStatuses(m_statuses);
    pushSubscription();
    updateIdleText();
}

void MainWindow::sendSubscription(SubscriptionQueue &queue, const QString &path, const std::function<QJsonObject()> &body)
{
    // Запросы одной подписки идут по очереди: ядро обрабатывает их в разных потоках, и
    // устаревший набор, отправленный раньше, мог бы применяться последним. Пока запрос в
    // пути, следующий только отмечается и потом уходит с текущим состоянием.
    if (!m_connection->isConnected())
        return;
    if (queue.inFlight) {
        queue.pending = true;
        return;
    }
    queue.inFlight = true;
    queue.pending = false;
    m_connection->request(QByteArrayLiteral("PUT"), path, body(), {}, this, [this, &queue, path, body](const ApiResult &) {
        queue.inFlight = false;
        if (queue.pending)
            sendSubscription(queue, path, body);
    });
}

void MainWindow::pushSubscription()
{
    sendSubscription(m_statusQueue, QStringLiteral("/subscriptions/status"), [this] {
        QJsonArray iids;
        for (const CheckedHost &host : m_tree->checkedHosts())
            iids.append(host.iid);
        return QJsonObject{{QStringLiteral("iids"), iids}};
    });
    pushThumbnailSubscription();
}

void MainWindow::pushHostInfoSubscription()
{
    // До загрузки настроек значение неизвестно: ложное «выключено» не отправляется.
    if (!m_connection->isConnected() || !m_data->loaded())
        return;
    const auto body = [this] {
        return QJsonObject{
            {QStringLiteral("enabled"),
             m_data->section(QStringLiteral("display")).value(QStringLiteral("query_info_on_ping")).toBool()},
            {QStringLiteral("fields"), QJsonArray::fromStringList(tooltipFields())}};
    };
    if (m_hostInfoSent && *m_hostInfoSent == body())
        return;
    m_hostInfoSent = body();
    sendSubscription(m_hostInfoQueue, QStringLiteral("/subscriptions/host-info"), body);
}

void MainWindow::pushThumbnailSubscription()
{
    sendSubscription(m_thumbnailQueue, QStringLiteral("/subscriptions/thumbnails"), [this] {
        QJsonArray iids;
        if (m_list->thumbnailMode())
            for (const QString &iid : m_list->allIids())
                iids.append(iid);
        return QJsonObject{{QStringLiteral("iids"), iids}, {QStringLiteral("icon_width"), m_viewToolbar->iconSize()}};
    });
}

void MainWindow::showThumbnailSettings()
{
    // Окно открывается со снимком настроек ядра; сохраняет только «Сохранить».
    m_connection->get(QStringLiteral("/thumbnails/settings"), this, [this](const ApiResult &result) {
        if (!result.ok) {
            QMessageBox::warning(this, QStringLiteral("Миниатюры"), result.message);
            return;
        }
        ThumbnailSettingsDialog dialog(m_connection, result.object().value(QStringLiteral("settings")).toObject(), this);
        dialog.widget()->setSourceState(result.object());
        if (dialog.exec() == QDialog::Accepted)
            loadThumbnailSettings();
    });
}

void MainWindow::handleVncAction(const QString &iid, const QString &action)
{
    QJsonObject host;
    for (const CheckedHost &checked : m_tree->checkedHosts()) {
        if (checked.iid == iid) {
            host = checked.host;
            break;
        }
    }
    const QString address = host.value(QStringLiteral("host")).toString();
    if (action == QLatin1String("view") || action == QLatin1String("control")) {
        openVncViewer(m_connection, iid, host.value(QStringLiteral("name")).toString(), address,
                      action == QLatin1String("control"), m_hostInfo);
        return;
    }
    if (action == QLatin1String("browser") && !nodeOfRef(iid).isEmpty()) {
        openNodeViewer(iid, false, QStringLiteral("VNC"));
        return;
    }
    if (action == QLatin1String("browser")) {
        // Экран хоста в браузере (сервер KRFB) через веб-сервер управления: ядро выдаёт
        // одноразовую ссылку входа, браузер получает по ней сессию.
        m_connection->request(
            QByteArrayLiteral("POST"), QStringLiteral("/web/viewer-link"),
            QJsonObject{{QStringLiteral("iid"), iid}, {QStringLiteral("view"), false}}, {}, this,
            [this](const ApiResult &result) {
                const QString url = result.object().value(QStringLiteral("url")).toString();
                if (result.ok && !url.isEmpty() && sessionuser::openUrl(QUrl(url)))
                    return;
                QString reason = result.ok ? QStringLiteral("Не удалось открыть браузер. Проверьте, что в системе "
                                                            "есть браузер по умолчанию (xdg-open).")
                                           : result.message;
                if (reason.isEmpty())
                    reason = QStringLiteral("ошибка");
                QMessageBox::warning(this, QStringLiteral("KRFB"),
                                     QStringLiteral("Не удалось открыть доступ (control):\n%1").arg(reason));
            });
        return;
    }
    const bool password = action == QLatin1String("password");
    const QString label = password ? QStringLiteral("Смена пароля VNC") : QStringLiteral("Перезапуск VNC");
    const QString mood = password ? QStringLiteral("lock") : QStringLiteral("wake");
    QJsonObject body;
    if (password) {
        bool ok = false;
        QString value = QInputDialog::getText(this, QStringLiteral("Сменить пароль VNC"),
                                              QStringLiteral("Новый пароль (пусто = сгенерировать):"), QLineEdit::Password,
                                              QString(), &ok);
        if (!ok)
            return;
        value = value.trimmed();
        if (value.isEmpty()) {
            static const QString alphabet =
                QStringLiteral("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789");
            for (int i = 0; i < 12; ++i)
                value.append(alphabet.at(int(QRandomGenerator::system()->bounded(int(alphabet.size())))));
            QMessageBox::information(this, QStringLiteral("Сменить пароль VNC"),
                                     QStringLiteral("Сгенерирован пароль:\n\n%1\n\n"
                                                    "Пароль отправляется на хост; скопируйте его сейчас.")
                                         .arg(value));
        }
        body.insert(QStringLiteral("password"), value);
    }
    m_status->setStatus(QStringLiteral("⏳ %1: %2…").arg(label, address), QStringLiteral("busy"), {}, mood);
    const QString path = QStringLiteral("/hosts/%1/vnc/%2").arg(iid, password ? QStringLiteral("password")
                                                                              : QStringLiteral("restart"));
    m_connection->request(
        QByteArrayLiteral("POST"), path, body.isEmpty() ? QJsonValue(QJsonObject()) : QJsonValue(body), {}, this,
        [this, label, mood, address](const ApiResult &result) {
            const QJsonObject data = result.object();
            if (result.ok && data.value(QStringLiteral("ok")).toBool()) {
                m_status->setStatus(QStringLiteral("✅ %1: %2").arg(label, address), QStringLiteral("ok"), {}, mood);
                return;
            }
            const QString error = result.ok ? data.value(QStringLiteral("error")).toString() : result.message;
            m_status->setStatus(QStringLiteral("❌ %1: %2 - %3")
                                    .arg(label, address, error.isEmpty() ? QStringLiteral("ошибка") : error),
                                QStringLiteral("error"), data.value(QStringLiteral("detail")).toString(), mood);
        },
        120000);
}

void MainWindow::showVeyonSettings()
{
    VeyonSettingsDialog dialog(m_connection, this);
    dialog.exec();
    // Служба могла быть запущена или остановлена: доступность Veyon сразу.
    refreshVeyonStatus();
}

void MainWindow::showVncSettings()
{
    m_connection->get(QStringLiteral("/vnc/settings"), this, [this](const ApiResult &result) {
        if (!result.ok) {
            QMessageBox::warning(this, QStringLiteral("Настройки VNC"), result.message);
            return;
        }
        VncSettingsDialog dialog(m_connection, result.object(), this);
        dialog.exec();
    });
}

void MainWindow::refreshVeyonStatus()
{
    if (!m_connection->isConnected())
        return;
    m_connection->request(QByteArrayLiteral("GET"), QStringLiteral("/veyon/status"), {},
                          {{QStringLiteral("refresh"), QStringLiteral("true")}}, this, [this](const ApiResult &result) {
                              if (!result.ok)
                                  return;
                              // available - Veyon можно использовать выбранным способом связи
                              // (напрямую достаточно ключа, без локального Veyon).
                              const QJsonObject data = result.object();
                              const bool available = data.value(QStringLiteral("available"))
                                                         .toBool(data.value(QStringLiteral("installed")).toBool());
                              const bool changed = available != m_veyonAvailable;
                              m_veyonAvailable = available;
                              m_list->setVeyonFeaturesAvailable(available);
                              applyToolbarVisibility();
                              // Появился или пропал источник Veyon: подсказка режима миниатюр.
                              if (changed)
                                  loadThumbnailSettings();
                          });
}

void MainWindow::runHostFeature(const QString &token, const QStringList &iids, bool single)
{
    if (iids.isEmpty())
        return;
    QHash<QString, QJsonObject> hosts;
    for (const CheckedHost &host : m_tree->checkedHosts())
        hosts.insert(host.iid, host.host);
    const QString address = single ? hosts.value(iids.first()).value(QStringLiteral("host")).toString() : QString();
    if (token == QLatin1String("power_on")) {
        // MAC-адрес у каждого хоста свой. Группа включает только хосты с MAC-адресом,
        // у одного хоста без него адрес спрашивается.
        auto macOf = [&hosts](const QString &iid) {
            return hosts.value(iid).value(QStringLiteral("mac_address")).toString().trimmed();
        };
        if (single) {
            QJsonObject args;
            if (macOf(iids.first()).isEmpty()) {
                bool ok = false;
                const QString mac = QInputDialog::getText(this, QStringLiteral("Включить (Wake-on-LAN)"),
                                                          QStringLiteral("MAC-адрес:"), QLineEdit::Normal, QString(), &ok);
                if (!ok || mac.trimmed().isEmpty())
                    return;
                args.insert(QStringLiteral("mac"), mac.trimmed());
            }
            m_features->run(token, iids, args, true, address);
            return;
        }
        QStringList withMac;
        for (const QString &iid : iids) {
            if (!macOf(iid).isEmpty())
                withMac.append(iid);
        }
        if (withMac.isEmpty()) {
            m_status->setStatus(QStringLiteral("⚠ %1: у выбранных хостов нет MAC-адреса").arg(featureLabel(token)),
                                QStringLiteral("error"), {}, featureMood(token));
            return;
        }
        // Первая строка хода считает все хосты, дальше - только запущенные.
        m_features->run(token, withMac, {}, false, {}, int(iids.size()));
        return;
    }
    const std::optional<QJsonObject> args = promptFeatureArgs(this, token);
    if (!args)
        return;
    m_features->run(token, iids, *args, single, address);
}

void MainWindow::runViewerFeature(const QString &iid, const QString &token)
{
    QPointer<VncViewerWindow> viewer = qobject_cast<VncViewerWindow *>(sender());
    const std::optional<QJsonObject> args = promptFeatureArgs(viewer ? static_cast<QWidget *>(viewer) : this, token);
    if (!args)
        return;
    m_features->run(token, {iid}, *args, true, viewer ? viewer->host() : QString(), -1,
                    [viewer](const QString &text, const QString &state, const QString &, const QString &) {
                        if (viewer)
                            viewer->showNotice(text, state);
                    });
}

void MainWindow::openTerminal(const QString &iid)
{
    m_connection->request(QByteArrayLiteral("GET"), QStringLiteral("/hosts/%1/terminal").arg(iid), {}, {}, this,
                          [this](const ApiResult &result) {
                              QString error = result.message;
                              if (result.ok && launchSshTerminal(result.object(), &error))
                                  return;
                              QMessageBox::critical(this, QStringLiteral("Ошибка"),
                                                    QStringLiteral("Не удалось открыть терминал:\n%1").arg(error));
                          });
}

DeviceInfoDialog *MainWindow::openDeviceInfo(const QString &iid)
{
    if (DeviceInfoDialog *existing = m_deviceInfo.value(iid)) {
        existing->showNormal();
        existing->raise();
        existing->activateWindow();
        return existing;
    }
    QJsonObject host;
    for (const CheckedHost &checked : m_tree->checkedHosts()) {
        if (checked.iid == iid) {
            host = checked.host;
            break;
        }
    }
    if (host.isEmpty()) {
        for (const DeviceTreeView::HostEntry &entry : m_tree->allHosts()) {
            if (entry.host.value(QStringLiteral("iid")).toString() == iid) {
                host = entry.host;
                break;
            }
        }
    }
    if (host.isEmpty())
        return nullptr;
    auto *dialog = new DeviceInfoDialog(m_connection, iid, host, m_statuses.value(iid, false), this);
    m_deviceInfo.insert(iid, dialog);
    dialog->show();
    return dialog;
}

PolkitEditorDialog *MainWindow::openPolkitEditor(const QString &iid, bool modal)
{
    QJsonObject host;
    for (const DeviceTreeView::HostEntry &entry : m_tree->allHosts()) {
        if (entry.host.value(QStringLiteral("iid")).toString() == iid) {
            host = entry.host;
            break;
        }
    }
    if (host.isEmpty()) {
        QMessageBox::information(this, QStringLiteral("Редактор политик"), QStringLiteral("Устройство не выбрано."));
        return nullptr;
    }
    auto *dialog = new PolkitEditorDialog(m_connection, iid, host.value(QStringLiteral("name")).toString(), this);
    m_polkit = dialog;
    if (modal)
        dialog->exec();
    else
        dialog->show();
    return modal ? nullptr : dialog;
}

KdeConfigDialog *MainWindow::openKdeConfig(const QString &iid, bool modal)
{
    QJsonObject host;
    for (const DeviceTreeView::HostEntry &entry : m_tree->allHosts()) {
        if (entry.host.value(QStringLiteral("iid")).toString() == iid) {
            host = entry.host;
            break;
        }
    }
    if (host.isEmpty())
        return nullptr;
    auto *dialog = new KdeConfigDialog(m_connection, iid, host.value(QStringLiteral("name")).toString(),
                                       host.value(QStringLiteral("host")).toString(), this);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    m_kde = dialog;
    if (modal) {
        dialog->exec();
        return nullptr;
    }
    dialog->show();
    return dialog;
}

RemoteRecordingDialog *MainWindow::openRemoteRecording(const QString &iid)
{
    QJsonObject host;
    for (const DeviceTreeView::HostEntry &entry : m_tree->allHosts()) {
        if (entry.host.value(QStringLiteral("iid")).toString() == iid) {
            host = entry.host;
            break;
        }
    }
    if (host.isEmpty()) {
        QMessageBox::information(this, QStringLiteral("Удалённая запись"), QStringLiteral("Устройство не выбрано."));
        return nullptr;
    }
    host.insert(QStringLiteral("iid"), iid);
    // Одно окно на хост: второе подключилось бы к той же сессии на хосте параллельно.
    m_recordings.removeAll(QPointer<RemoteRecordingDialog>());
    for (const QPointer<RemoteRecordingDialog> &existing : std::as_const(m_recordings)) {
        if (existing && existing->property("hostIid").toString() == iid && existing->isVisible()) {
            existing->showNormal();
            existing->raise();
            existing->activateWindow();
            return existing;
        }
    }
    auto *dialog = new RemoteRecordingDialog(m_connection, host, this);
    dialog->setProperty("hostIid", iid);
    m_recordings.append(dialog);
    dialog->show();
    return dialog;
}

DiskToolsDialog *MainWindow::openDiskTools(bool modal)
{
    // Окно одно: повторный вызов поднимает открытое.
    if (m_diskTools) {
        m_diskTools->raise();
        m_diskTools->activateWindow();
        return m_diskTools;
    }
    auto *dialog = new DiskToolsDialog(m_connection, m_tree->toApiTree(), this);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    // Инструмент получает дерево хостов на момент своего открытия.
    dialog->setTreeProvider([this] { return m_tree->toApiTree(); });
    m_diskTools = dialog;
    if (modal) {
        dialog->exec();
        return nullptr;
    }
    dialog->show();
    return dialog;
}

SnapshotsDialog *MainWindow::openSnapshots()
{
    DiskToolsDialog *tools = openDiskTools();
    return tools ? tools->openSnapshots() : nullptr;
}

CloneWizardDialog *MainWindow::openCloneWizard()
{
    DiskToolsDialog *tools = openDiskTools();
    return tools ? tools->openClone() : nullptr;
}

DiagnosticsDialog *MainWindow::openDiagnostics(bool modal)
{
    // Хосты - текущее дерево главного окна.
    auto *dialog = new DiagnosticsDialog(m_connection, m_tree->toApiTree(), this);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    m_diagnostics = dialog;
    if (modal) {
        dialog->exec();
        return nullptr;
    }
    dialog->show();
    return dialog;
}

FFmpegDialog *MainWindow::openFFmpeg(bool modal)
{
    auto *dialog = new FFmpegDialog(m_connection, this);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    m_ffmpeg = dialog;
    if (modal) {
        dialog->exec();
        return nullptr;
    }
    dialog->show();
    return dialog;
}

WebServerDialog *MainWindow::openWebServer(bool modal)
{
    auto *dialog = new WebServerDialog(m_connection, this);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setOpenGeneralSettings([this] { showCoreSettings(CoreSettingsDialog::PageResources); });
    dialog->setOpenThumbnailSettings([this] { showThumbnailSettings(); });
    m_webServer = dialog;
    if (modal) {
        dialog->exec();
        return nullptr;
    }
    dialog->show();
    return dialog;
}

AboutDialog *MainWindow::openAbout(bool modal)
{
    auto *dialog = new AboutDialog(m_connection, this);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    if (modal) {
        dialog->exec();
        return nullptr;
    }
    dialog->show();
    return dialog;
}

AgentsDialog *MainWindow::openAgents(bool modal)
{
    if (m_agents) {
        m_agents->show();
        m_agents->raise();
        m_agents->activateWindow();
        return m_agents;
    }
    auto *dialog = new AgentsDialog(m_connection, this);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    m_agents = dialog;
    if (modal) {
        dialog->exec();
        return nullptr;
    }
    dialog->show();
    return dialog;
}

NodeSettingsDialog *MainWindow::openNodeSettings(bool modal)
{
    auto *dialog = new NodeSettingsDialog(m_connection, this);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    if (modal) {
        dialog->exec();
        return nullptr;
    }
    dialog->show();
    return dialog;
}

ResourceMonitorDialog *MainWindow::openResourceMonitor()
{
    // Окно одно; закрытое создаётся заново.
    if (!m_resourceMonitor) {
        m_resourceMonitor = new ResourceMonitorDialog(m_connection, this);
        m_resourceMonitor->setAttribute(Qt::WA_DeleteOnClose);
    }
    m_resourceMonitor->show();
    m_resourceMonitor->raise();
    m_resourceMonitor->activateWindow();
    return m_resourceMonitor;
}

TopologyMapDialog *MainWindow::openTopology()
{
    // Окно одно и при закрытии только прячется: построенная карта живёт до выхода.
    if (!m_topology)
        m_topology = new TopologyMapDialog(m_connection, this);
    m_topology->show();
    m_topology->raise();
    m_topology->activateWindow();
    return m_topology;
}

CamerasDialog *MainWindow::openCameras()
{
    // Окно одно: повторный вызов поднимает открытое. Закрытие окна запись не останавливает.
    if (!m_cameras) {
        m_cameras = new CamerasDialog(m_connection, this);
        m_cameras->setAttribute(Qt::WA_DeleteOnClose);
    }
    m_cameras->show();
    m_cameras->raise();
    m_cameras->activateWindow();
    return m_cameras;
}

PingerDialog *MainWindow::openPinger(bool modal)
{
    auto *dialog = new PingerDialog(m_connection, this);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    m_pinger = dialog;
    if (modal) {
        dialog->exec();
        return nullptr;
    }
    dialog->show();
    return dialog;
}

void MainWindow::showSetupWizard()
{
    SetupWizardDialog dialog(m_connection, m_data, this);
    if (dialog.exec() != QDialog::Accepted)
        return;
    // Ядро уже сообщило об изменениях; список и задачи перечитываются, отметки снимаются.
    m_uncheckOnReload = true;
    reload();
    loadCommands(false);
}

void MainWindow::openSftp(const QString &iid, bool modal)
{
    QJsonObject host;
    for (const CheckedHost &checked : m_tree->checkedHosts()) {
        if (checked.iid == iid) {
            host = checked.host;
            break;
        }
    }
    if (host.isEmpty())
        return;
    host.insert(QStringLiteral("iid"), iid);
    if (!modal) {
        auto *dialog = new SftpDialog(m_connection, host, nullptr);
        dialog->setAttribute(Qt::WA_DeleteOnClose);
        m_sftpDialogs.append(dialog);
        dialog->show();
        return;
    }
    // Окно без родителя и модальное: своё место на панели задач, главное окно ждёт.
    SftpDialog dialog(m_connection, host, nullptr);
    m_sftpDialogs.append(&dialog);
    dialog.exec();
    m_sftpDialogs.removeAll(QPointer<SftpDialog>(&dialog));
    m_sftpDialogs.removeAll(QPointer<SftpDialog>());
}

void MainWindow::openNodeViewer(const QString &iid, bool view, const QString &title)
{
    // Хост удалённой ноды: экран открывается в браузере на веб-сервере ноды.
    m_connection->request(QByteArrayLiteral("POST"), QStringLiteral("/hosts/%1/node-viewer").arg(iid),
                          QJsonObject{{QStringLiteral("view"), view}}, {}, this, [this, title](const ApiResult &result) {
                              const QJsonObject data = result.object();
                              const QString url = data.value(QStringLiteral("url")).toString();
                              if (!result.ok || url.isEmpty()) {
                                  const QString error =
                                      result.ok ? data.value(QStringLiteral("error")).toString() : result.message;
                                  QMessageBox::warning(this, title,
                                                       error.isEmpty() ? QStringLiteral("VNC ноды недоступен.") : error);
                                  return;
                              }
                              if (!sessionuser::openUrl(QUrl(url)))
                                  QMessageBox::warning(this, title, QStringLiteral("Не удалось открыть браузер."));
                          });
}

void MainWindow::openVeyonAccess(const QString &iid, const QString &mode)
{
    if (!nodeOfRef(iid).isEmpty()) {
        openNodeViewer(iid, mode == QLatin1String("view"), QStringLiteral("Veyon"));
        return;
    }
    QString address;
    QString name;
    for (const CheckedHost &host : m_tree->checkedHosts()) {
        if (host.iid == iid) {
            address = host.host.value(QStringLiteral("host")).toString();
            name = host.host.value(QStringLiteral("name")).toString();
            break;
        }
    }
    m_connection->request(QByteArrayLiteral("POST"), QStringLiteral("/hosts/%1/veyon/remote-access").arg(iid),
                          QJsonObject{{QStringLiteral("mode"), mode}}, {}, this,
                          [this, iid, name, mode, address](const ApiResult &result) {
                              // Прямое подключение: окно VNC программы через туннель ядра к Veyon Server.
                              if (result.ok
                                  && result.object().value(QStringLiteral("viewer")).toString() == QLatin1String("tunnel")) {
                                  VncViewerWindow *viewer = openVncViewer(m_connection, iid, name, address,
                                                                          mode == QLatin1String("control"), m_hostInfo, true);
                                  connect(viewer, &VncViewerWindow::featureRequested, this, &MainWindow::runViewerFeature,
                                          Qt::UniqueConnection);
                                  return;
                              }
                              // Ядро-служба без рабочего стола: окно Veyon запускает клиент.
                              const QJsonArray launch = result.object().value(QStringLiteral("launch")).toArray();
                              if (result.ok && !launch.isEmpty()) {
                                  QStringList args;
                                  for (const QJsonValue &part : launch)
                                      args << part.toString();
                                  const QString program = args.takeFirst();
                                  if (sessionuser::startDetached(program, args))
                                      return;
                              } else if (result.ok && result.object().value(QStringLiteral("ok")).toBool()) {
                                  return;
                              }
                              const QString modeText =
                                  mode == QLatin1String("view") ? QStringLiteral("просмотр") : QStringLiteral("управление");
                              QMessageBox::warning(this, QStringLiteral("Veyon"),
                                                   QStringLiteral("Не удалось запустить Veyon (%1).\n\n"
                                                                  "Проверьте, что veyon-cli установлен и доступен в PATH.\n"
                                                                  "Хост: %2")
                                                       .arg(modeText, address));
                          });
}

void MainWindow::loadThumbnailSettings()
{
    m_connection->get(QStringLiteral("/thumbnails/settings"), this, [this](const ApiResult &result) {
        if (!result.ok)
            return;
        const QJsonObject data = result.object();
        const QJsonObject settings = data.value(QStringLiteral("settings")).toObject();
        const bool plain = settings.value(QStringLiteral("style")).toString() == QLatin1String("plain");
        {
            const QSignalBlocker blocker(m_viewToolbar->thumbnailStyle);
            m_viewToolbar->thumbnailStyle->setChecked(plain);
        }
        m_list->setThumbnailStyle(plain);
        m_list->setThumbnailRequireOnline(settings.value(QStringLiteral("require_online")).toBool(true));
        // Временная недоступность источника не выключает режим: только подсказка.
        m_viewToolbar->thumbnails->setToolTip(data.value(QStringLiteral("available")).toBool(true)
                                                  ? QStringLiteral("Показывать миниатюры экранов (вместо иконок)")
                                                  : QStringLiteral("Выбранный источник сейчас недоступен. Настройки и режим сохранены."));
    });
}

void MainWindow::saveTree(const std::function<void()> &onSaved)
{
    if (!m_connection->isConnected())
        return;
    QJsonObject body{{QStringLiteral("tree"), m_tree->toApiTree()}};
    if (m_revision >= 0)
        body.insert(QStringLiteral("expected_revision"), m_revision);
    m_connection->request(QByteArrayLiteral("PUT"), QStringLiteral("/hosts/tree"), body, {}, this,
                          [this, onSaved](const ApiResult &result) {
                              if (result.ok) {
                                  m_revision = result.object().value(QStringLiteral("revision")).toInt();
                                  // Новым хостам iid назначило ядро: без перечитывания их нельзя
                                  // отметить и изменить.
                                  if (m_tree->hasHostsWithoutIid())
                                      reload();
                                  if (onSaved)
                                      onSaved();
                                  return;
                              }
                              if (result.code == QLatin1String("conflict")) {
                                  QMessageBox::information(this, QStringLiteral("Список хостов"),
                                                           QStringLiteral("Список хостов изменился. Он обновлён, повторите действие."));
                              } else {
                                  QMessageBox::warning(this, QStringLiteral("Список хостов"), result.message);
                              }
                              reload();
                          });
}

void MainWindow::onEvent(const QJsonObject &event)
{
    const QString type = event.value(QStringLiteral("type")).toString();
    const QJsonObject data = event.value(QStringLiteral("data")).toObject();
    if (type == QLatin1String("web.state") && m_webServer)
        m_webServer->handleEvent(type, data);
    if (m_agents && (type.startsWith(QLatin1String("agents.")) || type == QLatin1String("hosts.changed")
                     || type == QLatin1String("commands.changed")))
        m_agents->handleEvent(type, data);
    // Сервер не запустился: порт занят службой, программой другого пользователя или другой
    // программой (в том числе при автозапуске). Одно предупреждение на причину.
    if ((type == QLatin1String("web.state") || type == QLatin1String("nodes.server"))
        && data.value(QStringLiteral("conflict")).isObject()) {
        const bool web = type == QLatin1String("web.state");
        const QString text = QStringLiteral("⚠ %1 не запущен: %2 (%3)")
                                 .arg(web ? QStringLiteral("Веб-сервер") : QStringLiteral("Сервер ноды"),
                                      data.value(QStringLiteral("error")).toString(),
                                      web ? QStringLiteral("Настройки > Удалённое управление > Веб-сервер управления")
                                          : QStringLiteral("Настройки > Данные > Ноды"));
        if (!m_portWarnings.contains(text)) {
            m_portWarnings.insert(text);
            showStatus(text, QStringLiteral("error"));
        }
    }
    // Место хранения переключено: программа запускается заново с новыми данными (ядро программы завершается,
    // служба остаётся). Служба рассылает событие всем клиентам: чужое переключение их не касается.
    if (type == QLatin1String("storage.mode_changed")) {
        const QString initiator = data.value(QStringLiteral("client_id")).toString();
        if (initiator.isEmpty() || initiator == m_connection->clientId())
            restartApplication();
        return;
    }
    // Данные перенесены (миграция, импорт): перечитать дерево и задачи.
    if (type == QLatin1String("storage.reloaded"))
        reload();
    // Записи нод, подключения и деревья хостов нод: секции перечитываются пачкой.
    if (type == QLatin1String("nodes.changed") || type == QLatin1String("nodes.hosts")
        || type == QLatin1String("nodes.state"))
        m_nodesTimer.start(150);
    if (type == QLatin1String("nodes.state") && !data.value(QStringLiteral("online")).toBool()
        && !data.value(QStringLiteral("error")).toString().isEmpty()) {
        const QString iid = data.value(QStringLiteral("iid")).toString();
        QString name = m_nodeTitles.value(iid, data.value(QStringLiteral("name")).toString());
        showStatus(QStringLiteral("⚠ Нода недоступна: %1").arg(name.isEmpty() ? iid : name), QStringLiteral("error"));
    }
    if (type.startsWith(QLatin1String("topology.")) && m_topology)
        m_topology->handleEvent(type, data);
    if (type.startsWith(QLatin1String("media.")) && m_ffmpeg)
        m_ffmpeg->handleEvent(type, data);
    // Окно камер слушает свои события и смену раздела camera настроек.
    if (m_cameras) {
        if (type.startsWith(QLatin1String("cameras.")))
            m_cameras->handleEvent(type, data);
        else if (type == QLatin1String("settings.changed")
                 && data.value(QStringLiteral("keys")).toArray().contains(QStringLiteral("camera")))
            m_cameras->settingsChanged();
    }
    if (type == QLatin1String(protocol::event::HostsChanged)) {
        const QJsonValue revision = data.value(QStringLiteral("revision"));
        if (m_revision < 0 || !revision.isDouble() || revision.toInt() > m_revision)
            m_reloadTimer.start(100);
    } else if (type == QLatin1String(protocol::event::StatusChanged)) {
        for (const QJsonValue &value : data.value(QStringLiteral("items")).toArray()) {
            const QJsonObject item = value.toObject();
            const QString iid = item.value(QStringLiteral("iid")).toString();
            const QJsonValue online = item.value(QStringLiteral("online"));
            if (online.isBool())
                m_statuses.insert(iid, online.toBool());
            else
                m_statuses.remove(iid);
        }
        m_tree->setStatuses(m_statuses);
        m_list->setStatuses(m_statuses);
    } else if (type == QLatin1String(protocol::event::CoreShutdown)) {
        showStatus(QStringLiteral("Ядро завершает работу"), QStringLiteral("busy"));
    } else if (type == QLatin1String(protocol::event::ThumbnailFrame)) {
        // Кадры подписки этого клиента; события других клиентов не для него.
        if (data.value(QStringLiteral("client_id")).toString() == m_connection->clientId())
            m_list->applyThumbnail(data.value(QStringLiteral("iid")).toString(), data.value(QStringLiteral("status")).toString(),
                                   data.value(QStringLiteral("backend")).toString(),
                                   QByteArray::fromBase64(data.value(QStringLiteral("data")).toString().toLatin1()));
    } else if (type == QLatin1String("settings.changed") &&
               data.value(QStringLiteral("keys")).toArray().contains(QStringLiteral("thumbnails"))) {
        loadThumbnailSettings();
    } else if (type == QLatin1String("settings.changed") &&
               data.value(QStringLiteral("keys")).toArray().contains(QStringLiteral("custom_toolbar"))) {
        loadCustomToolbars();
    } else if (type.startsWith(QLatin1String("polkit."))) {
        if (m_polkit)
            m_polkit->handleEvent(type, data);
    } else if (type.startsWith(QLatin1String("kde."))) {
        if (m_kde)
            m_kde->handleEvent(type, data);
    } else if (type.startsWith(QLatin1String("diagnostics."))) {
        if (m_diagnostics)
            m_diagnostics->handleEvent(type, data);
    } else if (type.startsWith(QLatin1String("snapshots.")) || type.startsWith(QLatin1String("clone."))
               || type.startsWith(QLatin1String("partitions."))) {
        // Состояние DNO Recovery хостов: отметка и подсказка списка.
        if (type == QLatin1String("partitions.agent"))
            m_hostInfo->applyRecoveryAgent(data);
        else if (type == QLatin1String("partitions.job"))
            m_hostInfo->applyRecoveryJob(data.value(QStringLiteral("job")).toObject());
        if (m_diskTools)
            m_diskTools->handleEvent(type, data);
    } else if (type.startsWith(QLatin1String("pinger."))) {
        if (m_pinger)
            m_pinger->handleEvent(type, data);
    } else if (type.startsWith(QLatin1String("recording."))) {
        if (type == QLatin1String("recording.local"))
            m_hostInfo->setLocalRecordings(data.value(QStringLiteral("items")).toArray());
        for (const QPointer<RemoteRecordingDialog> &dialog : m_recordings) {
            if (dialog)
                dialog->handleEvent(type, data);
        }
    } else if (type.startsWith(QLatin1String("device_info."))) {
        if (DeviceInfoDialog *dialog = m_deviceInfo.value(data.value(QStringLiteral("iid")).toString()))
            dialog->handleEvent(type, data);
    } else if (type == QLatin1String("host_info.updated")) {
        m_hostInfo->handleEvent(data);
        // Причина, по которой сведения не собраны (отказ SSH, sudo, таймаут), видна в строке состояния:
        // иначе у хоста «в сети» просто пусто. Одна и та же ошибка хоста показывается один раз.
        const QString error = data.value(QStringLiteral("error")).toString().trimmed();
        const QString iid = data.value(QStringLiteral("iid")).toString();
        // Только при включённом сборе сведений: окно VNC запрашивает их и само, у хоста без SSH это не ошибка.
        const bool querying = m_data->section(QStringLiteral("display")).value(QStringLiteral("query_info_on_ping")).toBool();
        if (querying && !error.isEmpty() && m_hostInfoErrors.value(iid) != error) {
            m_hostInfoErrors.insert(iid, error);
            QString name = m_tree->hostPaths().value(iid).section(QStringLiteral(" → "), -1);
            if (name.isEmpty())
                name = iid;
            showStatus(QStringLiteral("⚠ Сведения о хосте %1 не получены: %2").arg(name, error.section(QLatin1Char('\n'), 0, 0)),
                       QStringLiteral("error"));
        } else if (error.isEmpty()) {
            m_hostInfoErrors.remove(iid);
        }
    } else if (type == QLatin1String(protocol::event::FeatureResult)) {
        m_features->handleEvent(data);
    } else if (type.startsWith(QLatin1String("sftp.")) || type.startsWith(QLatin1String("terminal."))) {
        for (const QPointer<SftpDialog> &dialog : m_sftpDialogs) {
            if (dialog)
                dialog->handleEvent(type, data);
        }
    } else if (type == QLatin1String(protocol::event::CommandsChanged)) {
        loadCommands(false);
    } else if (type.startsWith(QLatin1String(protocol::event::JobPrefix))) {
        m_jobs->handleEvent(event);
    }
}

void MainWindow::onState(CoreConnection::State state, const QString &text)
{
    const bool online = state == CoreConnection::State::Connected;
    m_tree->setEnabled(online);
    m_treeToolbar->addFolder->setEnabled(online);
    m_treeToolbar->addDevice->setEnabled(online);
    m_treeToolbar->addRange->setEnabled(online);
    m_treeToolbar->sort->setEnabled(online);
    if (!online) {
        for (const QPointer<SftpDialog> &dialog : m_sftpDialogs) {
            if (dialog)
                dialog->connectionLost();
        }
    }
    if (online)
        updateIdleText();
    else if (!text.isEmpty())
        showStatus(text, state == CoreConnection::State::Connecting ? QStringLiteral("busy") : QStringLiteral("error"));
}

void MainWindow::updateIdleText()
{
    const int n = static_cast<int>(m_tree->checkedHosts().size());
    m_status->setIdleText(n == 0 ? QStringLiteral("Готово") : QStringLiteral("Отмечено: %1 %2").arg(n).arg(pluralHosts(n)));
    if (m_connection->isConnected() && m_status->state() != QLatin1String("idle"))
        m_status->setStatus(n == 0 ? QStringLiteral("Готово") : QStringLiteral("Отмечено: %1 %2").arg(n).arg(pluralHosts(n)));
}

void MainWindow::showFirstRunWizard()
{
    // Данные прежней версии мастер находит сам: тогда его первый шаг - «Миграция».
    showWizardIfNoData();
}

void MainWindow::showWizardIfNoData()
{
    m_connection->get(QStringLiteral("/setup/status"), this, [this](const ApiResult &status) {
        if (status.ok && status.object().value(QStringLiteral("first_run")).toBool())
            QTimer::singleShot(100, this, &MainWindow::showSetupWizard);
    });
}

void MainWindow::openMigration(bool modal)
{
    auto *dialog = new MigrationDialog(m_connection, this);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    if (modal)
        dialog->exec();
    else
        dialog->open();
}

void MainWindow::restartApplication()
{
    if (m_restarting)
        return;
    m_restarting = true;
    QStringList args = QCoreApplication::arguments().mid(1);
    if (!args.contains(QStringLiteral("--wait-lock")))
        args << QStringLiteral("--wait-lock");
    if (!QProcess::startDetached(QCoreApplication::applicationFilePath(), args)) {
        m_restarting = false;
        showStatus(QStringLiteral("❌ Не удалось перезапустить программу: запустите её вручную"), QStringLiteral("error"));
        return;
    }
    qApp->setProperty("dnoQuitting", true);
    QTimer::singleShot(0, qApp, &QCoreApplication::quit);
}

void MainWindow::setStorageNotice(const QString &text)
{
    if (!text.isEmpty())
        showStatus(QStringLiteral("⚠ %1: работа с пользовательскими данными").arg(text), QStringLiteral("error"));
}

void MainWindow::showStatus(const QString &text, const QString &state)
{
    m_status->setStatus(text, state);
}

// --- Хост и диапазон IP ----------------------------------------------------------------------

void MainWindow::addDevice(const QStringList &folder)
{
    auto *dialog = new DeviceEditDialog(m_data, {}, this);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    connect(dialog, &DeviceEditDialog::submitted, this, [this, dialog, folder] {
        QJsonObject body{{QStringLiteral("folder"), QJsonArray::fromStringList(folder)},
                         {QStringLiteral("host"), dialog->values()}};
        m_connection->request(QByteArrayLiteral("POST"), QStringLiteral("/hosts"), body, {}, dialog,
                              [dialog](const ApiResult &result) {
                                  dialog->setBusy(false);
                                  if (result.ok)
                                      dialog->accept();
                                  else
                                      dialog->showError(result.message);
                              });
    });
    dialog->open();
}

void MainWindow::editHost(const QString &iid)
{
    m_connection->get(QStringLiteral("/hosts/%1").arg(iid), this, [this, iid](const ApiResult &result) {
        if (!result.ok) {
            QMessageBox::warning(this, QStringLiteral("Редактирование устройства"), result.message);
            return;
        }
        const QJsonObject host = result.object().value(QStringLiteral("host")).toObject();
        auto *dialog = new DeviceEditDialog(m_data, host, this);
        dialog->setAttribute(Qt::WA_DeleteOnClose);
        // Агент хоста: состояние из отчётов и привязка (действия сразу, без «OK»).
        dialog->tabs()->addTab(new HostAgentTab(m_connection, iid), QStringLiteral("Агент"));
        connect(dialog, &DeviceEditDialog::submitted, this, [this, dialog, iid] {
            const QJsonObject changes = dialog->changes();
            if (changes.isEmpty()) {
                dialog->accept();
                return;
            }
            m_connection->request(QByteArrayLiteral("PATCH"), QStringLiteral("/hosts/%1").arg(iid),
                                  QJsonObject{{QStringLiteral("fields"), changes}}, {}, dialog,
                                  [dialog](const ApiResult &patched) {
                                      dialog->setBusy(false);
                                      if (patched.ok)
                                          dialog->accept();
                                      else
                                          dialog->showError(patched.message);
                                  });
        });
        dialog->open();
    });
}

void MainWindow::addIpRange(const QStringList &folder)
{
    auto *dialog = new IpRangeDialog(m_data, this);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    connect(dialog, &QDialog::accepted, this, [this, dialog, folder] {
        // Хосты дописываются в папку, дерево сохраняется.
        const QList<QJsonObject> devices = dialog->devices(false);
        if (!devices.isEmpty())
            m_tree->appendHosts(folder, devices);
    });
    dialog->open();
}

// --- Сканер хостов ---------------------------------------------------------------------------

void MainWindow::showScannerDialog()
{
    if (!m_scannerDialog) {
        m_scannerDialog = new IPScannerDialog(m_connection, this);
        connect(m_scannerDialog, &IPScannerDialog::devicesExported, this, &MainWindow::importScannerDevices);
    }
    m_scannerDialog->setModal(false);
    m_scannerDialog->show();
    m_scannerDialog->raise();
    m_scannerDialog->activateWindow();
}

void MainWindow::importScannerDevices(const QList<QJsonObject> &devices)
{
    QStandardItem *target = m_tree->importTargetFolder();
    QStandardItem *root = m_tree->localRoot();
    const int defaultPort = m_data->sshPort();
    // Совпадение - адрес (без учёта регистра) и SSH-порт во всём дереве.
    const auto endpoint = [defaultPort](const QJsonObject &host) {
        const int port = host.value(QStringLiteral("port")).toInt();
        return qMakePair(host.value(QStringLiteral("host")).toString().trimmed().toCaseFolded(), port ? port : defaultPort);
    };
    const auto folderText = [](const QStringList &path) {
        return path.isEmpty() ? QStringLiteral("Корень") : path.join(QStringLiteral(" / "));
    };
    const QString targetText = folderText(target == root ? QStringList() : m_tree->pathOf(target));
    QList<QPair<QPair<QString, int>, QStringList>> known;
    const auto findKnown = [&known](const QPair<QString, int> &key) -> QStringList * {
        for (auto &entry : known)
            if (entry.first == key)
                return &entry.second;
        return nullptr;
    };
    for (const DeviceTreeView::HostEntry &entry : m_tree->allHosts()) {
        const auto key = endpoint(entry.host);
        if (QStringList *locations = findKnown(key))
            locations->append(folderText(entry.folderPath));
        else
            known.append({key, {folderText(entry.folderPath)}});
    }
    QList<ScannerDuplicate> duplicates;
    QSet<int> duplicateIndices;
    for (int index = 0; index < devices.size(); ++index) {
        const QJsonObject &device = devices.at(index);
        const auto key = endpoint(device);
        if (const QStringList *locations = findKnown(key)) {
            duplicateIndices.insert(index);
            QStringList unique;
            for (const QString &location : *locations)
                if (!unique.contains(location))
                    unique.append(location);
            const QString name = device.value(QStringLiteral("name")).toString();
            const QString host = device.value(QStringLiteral("host")).toString();
            duplicates.append({index, name.isEmpty() ? host : name, QStringLiteral("%1 : %2").arg(host).arg(key.second),
                               unique.join(QStringLiteral("; "))});
        } else {
            known.append({key, {QStringLiteral("%1 (в этом импорте)").arg(targetText)}});
        }
    }
    QSet<int> allowed;
    if (!duplicates.isEmpty()) {
        QWidget *parent = m_scannerDialog ? static_cast<QWidget *>(m_scannerDialog) : this;
        ScannerDuplicatesDialog dialog(duplicates, static_cast<int>(devices.size() - duplicates.size()), targetText, parent);
        if (dialog.exec() != QDialog::Accepted)
            return;
        allowed = dialog.selectedIndices();
    }
    QList<QJsonObject> added;
    QStringList addedHosts;
    for (int index = 0; index < devices.size(); ++index) {
        if (duplicateIndices.contains(index) && !allowed.contains(index))
            continue;
        added.append(devices.at(index));
        addedHosts.append(devices.at(index).value(QStringLiteral("host")).toString());
    }
    if (added.isEmpty())
        return;
    // Хосты дописываются в конец папки, дерево сохраняется (ядро назначит iid).
    m_tree->appendHostsTo(target, added);
    m_tree->applyFilter(m_filter->text());
    if (m_scannerDialog)
        m_scannerDialog->uncheckHosts(addedHosts);
}

// --- Импорт и экспорт списка -----------------------------------------------------------------

void MainWindow::importHostList()
{
    const QString path = QFileDialog::getOpenFileName(this, QStringLiteral("Загрузить файл"), QString(),
                                                      QStringLiteral("JSON Files (*.json)"));
    if (!path.isEmpty())
        importHostListFile(path);
}

void MainWindow::importHostListFile(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        QMessageBox::critical(this, QStringLiteral("Ошибка импорта"),
                              QStringLiteral("Не удалось открыть файл: %1").arg(file.errorString()));
        return;
    }
    const QJsonObject body{{QStringLiteral("content"), QString::fromUtf8(file.readAll())}};
    m_connection->request(QByteArrayLiteral("POST"), QStringLiteral("/hosts-file"), body, {}, this,
                          [this](const ApiResult &result) {
                              if (!result.ok) {
                                  QMessageBox::critical(this, QStringLiteral("Ошибка импорта"), result.message);
                                  return;
                              }
                              // После загрузки списка отметки сняты, список пуст.
                              m_uncheckOnReload = true;
                              reload();
                              // Пропущенные поля и записи файла - отдельным сообщением.
                              const QString warnings = importWarningsText(result.object());
                              if (!warnings.isEmpty())
                                  QMessageBox::warning(this, QStringLiteral("Импорт"), warnings);
                          });
}

void MainWindow::importCompCab()
{
    m_connection->get(QStringLiteral("/comp-cab/defaults"), this, [this](const ApiResult &defaults) {
        QString start;
        if (defaults.ok) {
            const QJsonArray files = defaults.object().value(QStringLiteral("files")).toArray();
            if (!files.isEmpty())
                start = files.first().toString();
        }
        const QString path = QFileDialog::getOpenFileName(this, QStringLiteral("Импорт из comp-cab-setup"), start,
                                                          QStringLiteral("Хосты (*.json *.txt);;Все файлы (*)"));
        if (!path.isEmpty())
            importCompCabFile(path);
    });
}

void MainWindow::importCompCabFile(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        QMessageBox::warning(this, QStringLiteral("Импорт"),
                             QStringLiteral("Не удалось прочитать файл: %1").arg(file.errorString()));
        return;
    }
    const QJsonObject body{{QStringLiteral("content"), QString::fromUtf8(file.readAll())}};
    m_connection->request(QByteArrayLiteral("POST"), QStringLiteral("/comp-cab/import"), body, {}, this,
                          [this](const ApiResult &result) {
                              if (!result.ok) {
                                  QMessageBox::warning(this, QStringLiteral("Импорт"),
                                                       QStringLiteral("Не удалось прочитать файл: %1").arg(result.message));
                                  return;
                              }
                              const QJsonObject data = result.object();
                              const int added = data.value(QStringLiteral("added")).toInt();
                              if (added == 0) {
                                  QMessageBox::information(this, QStringLiteral("Импорт"),
                                                           withImportWarnings(QStringLiteral("Новых хостов не найдено."), data));
                                  return;
                              }
                              reload();
                              QString text = QStringLiteral("Добавлено хостов: %1").arg(added);
                              const int skipped = static_cast<int>(data.value(QStringLiteral("skipped")).toArray().size());
                              if (skipped > 0)
                                  text += QStringLiteral("\nПропущено: %1").arg(skipped);
                              QMessageBox::information(this, QStringLiteral("Импорт"), withImportWarnings(text, data));
                          });
}

void MainWindow::exportHostList()
{
    const QString path = QFileDialog::getSaveFileName(this, QStringLiteral("Экспортировать список хостов"), QString(),
                                                      QStringLiteral("JSON Files (*.json)"));
    if (!path.isEmpty())
        exportHostListFile(path);
}

void MainWindow::exportHostListFile(const QString &path)
{
    // Сначала текущее дерево в hosts.json, затем копия в выбранный файл.
    saveTree([this, path] {
        m_connection->get(QStringLiteral("/hosts-file"), this, [this, path](const ApiResult &result) {
            bool written = false;
            if (result.ok) {
                QSaveFile file(path);
                if (file.open(QIODevice::WriteOnly)) {
                    file.write(result.object().value(QStringLiteral("text")).toString().toUtf8());
                    written = file.commit();
                }
            }
            if (written) {
                showStatus(QStringLiteral("✅ Дерево сохранено в %1").arg(path), QStringLiteral("ok"));
            } else {
                showStatus(QStringLiteral("❌ Не удалось сохранить файл"), QStringLiteral("error"));
                QMessageBox::critical(this, QStringLiteral("Ошибка"), QStringLiteral("Не удалось сохранить файл"));
            }
        });
    });
}

// --- Окна настроек ---------------------------------------------------------------------------

void MainWindow::showCredentials()
{
    auto *dialog = new CredentialsDialog(m_data, this);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->open();
}

void MainWindow::showSshKeys()
{
    auto *dialog = new SshKeysDialog(m_connection, this);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->open();
}

void MainWindow::showConfig()
{
    auto *dialog = new ConfigDialog(m_data, this);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    connect(dialog, &ConfigDialog::appearanceChanged, this, &MainWindow::refreshIcons);
    dialog->open();
}

void MainWindow::showCoreSettings(int page)
{
    // Окно одно: повторный вызов поднимает открытое и переключает страницу.
    if (m_coreSettings) {
        m_coreSettings->tabs()->setCurrentIndex(page);
        m_coreSettings->raise();
        m_coreSettings->activateWindow();
        return;
    }
    auto *dialog = new CoreSettingsDialog(m_data, this);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->tabs()->setCurrentIndex(page);
    connect(dialog->storageTab(), &StorageTab::restartRequested, this, &MainWindow::restartApplication);
    connect(dialog, &CoreSettingsDialog::veyonRequested, this, &MainWindow::showVeyonSettings);
    connect(dialog, &CoreSettingsDialog::vncRequested, this, &MainWindow::showVncSettings);
    connect(dialog, &CoreSettingsDialog::thumbnailsRequested, this, &MainWindow::showThumbnailSettings);
    connect(dialog, &CoreSettingsDialog::webServerRequested, this, [this] { openWebServer(); });
    connect(dialog, &CoreSettingsDialog::nodesRequested, this, [this] { openNodeSettings(); });
    m_coreSettings = dialog;
    dialog->open();
}

void MainWindow::refreshIcons()
{
    // Открытая карта сети: иконки узлов под текущую тему.
    if (m_topology)
        m_topology->refreshIcons();
    // Действия и кнопки с ключом иконки (меню, тулбары).
    for (QAction *action : findChildren<QAction *>()) {
        const QString key = action->property("dnoIconKey").toString();
        if (!key.isEmpty())
            action->setIcon(action->property("dnoToggle").toBool() ? icons::toggleIcon(key) : icons::icon(key));
    }
    for (QAbstractButton *button : findChildren<QAbstractButton *>()) {
        const QString key = button->property("dnoIconKey").toString();
        if (!key.isEmpty())
            button->setIcon(icons::icon(key));
    }
    m_tree->refreshIcons();
    m_list->setStatuses(m_statuses);
    // Рамка миниатюр - из новой темы иконок: кадры перерисовываются сразу.
    thumbs::resetCache();
    m_list->refreshThumbnails();
    m_results->refreshIcons();
    m_taskCombo->refreshIcons();
    for (const CustomToolbarPanel &panel : std::as_const(*m_customPanels))
        if (CustomCommandToolbar *toolbar = m_customToolbars.value(panel.iid))
            toolbar->refreshIcons(panel);
    m_tray->refreshIcons();
}

QStringList MainWindow::tooltipFields() const
{
    QStringList fields;
    for (QAction *action : m_viewToolbar->hostInfoMenu->actions()) {
        if (!action->isSeparator() && action->isChecked())
            fields << action->data().toString();
    }
    return fields;
}

void MainWindow::syncTooltipMenu()
{
    const QJsonValue stored = m_data->section(QStringLiteral("display")).value(QStringLiteral("tooltip_fields"));
    QStringList fields;
    for (const QJsonValue &value : stored.toArray())
        fields << value.toString();
    if (!stored.isArray())
        fields = hostinfo::defaultTooltipFields();
    for (QAction *action : m_viewToolbar->hostInfoMenu->actions()) {
        if (action->isSeparator())
            continue;
        const QSignalBlocker blocker(action);
        action->setChecked(fields.contains(action->data().toString()));
    }
}

void MainWindow::onTooltipFieldsChanged()
{
    // Выбор хранится у пользователя (профиль); ядру нужны только живые поля - их у хостов нод запрашивает оно
    // само, поэтому они уходят вместе с подпиской на сведения.
    ClientSettings().setValues({{QStringLiteral("tooltip_fields"), tooltipFields()}});
    m_data->applyClientSettings();
}

void MainWindow::applyHostInfoSetting()
{
    // Кнопка состава подсказки активна при сборе сведений и «Информации о хосте».
    const QJsonObject display = m_data->section(QStringLiteral("display"));
    const bool live = display.value(QStringLiteral("query_info_on_ping")).toBool()
                      && display.value(QStringLiteral("tooltip_info_on_ping")).toBool();
    m_viewToolbar->hostInfo->setEnabled(live);
    m_viewToolbar->hostInfo->setToolTip(live ? QStringLiteral("Информация в тултипе хоста")
                                             : QStringLiteral("Информация в тултипе хоста недоступна: включите\n"
                                                              "«Запрашивать сведения при пинге» и «Информация о хосте»\n"
                                                              "в настройках (вкладка «Отображение»)"));
    m_list->setInfoDisplay(tooltipFields(), live, display.value(QStringLiteral("user_mode")).toString(), m_data->sshPort());
}

void MainWindow::applyCoreSettings()
{
    const QJsonObject settings = m_data->settings();
    const QJsonObject display = settings.value(QStringLiteral("display")).toObject();
    QStringList enabled;
    for (const QJsonValue &value : display.value(QStringLiteral("host_captions")).toArray())
        enabled.append(value.toString());
    QStringList order;
    for (const QJsonValue &value : display.value(QStringLiteral("host_caption_order")).toArray())
        order.append(value.toString());
    if (order.isEmpty())
        order = {QStringLiteral("name"), QStringLiteral("host"), QStringLiteral("hostname"), QStringLiteral("user")};
    // Поля из сведений (имя компьютера, пользователь) - только при сборе сведений.
    const bool query = display.value(QStringLiteral("query_info_on_ping")).toBool();
    QStringList fields;
    for (const QString &key : order) {
        if (enabled.contains(key) && (key == QLatin1String("name") || key == QLatin1String("host") ||
                                      (query && hostinfo::isCollectedCaptionField(key))))
            fields.append(key);
    }
    m_list->setCaptionFields(fields.isEmpty() ? QStringList{QStringLiteral("name")} : fields);
    m_list->setGroupOrder(display.value(QStringLiteral("group_order")).toString());
    syncTooltipMenu();
    applyHostInfoSetting();
    pushHostInfoSubscription();
    m_status->setKaomojiEnabled(settings.value(QStringLiteral("kaomoji_enabled")).toBool(true));
    m_tree->setSshPort(m_data->sshPort());
    m_settings.expand = settings.value(QStringLiteral("expand")).toBool(false);
}

// --- Задачи и их выполнение (этап B) ---------------------------------------------------------

void MainWindow::loadCommands(bool initial)
{
    m_connection->get(QStringLiteral("/commands"), this, [this, initial](const ApiResult &result) {
        if (!result.ok)
            return;
        const QJsonObject data = result.object();
        const QJsonArray tasks = data.value(QStringLiteral("tasks")).toArray();
        const QString error = data.value(QStringLiteral("error")).toString();
        m_commandsLoaded = true;
        m_commandTasks = tasks;
        m_list->setTasks(tasks);
        rebuildCustomToolbars();
        if (!error.isEmpty()) {
            m_taskCombo->loadTasks({});
            if (error != m_commandsError) {
                m_commandsError = error;
                m_status->setStatus(QStringLiteral("❌ Задачи не загружены"), QStringLiteral("error"));
                QMessageBox::warning(this, QStringLiteral("Задачи не загружены"),
                                     QStringLiteral("Не удалось загрузить список задач:\n%1\n\n"
                                                    "Файл не будет перезаписан, пока его не исправят "
                                                    "или не заменят импортом задач.")
                                         .arg(error));
            }
            return;
        }
        m_commandsError.clear();
        // При запуске выбирается первая задача, при
        // перечитывании выбор сохраняется, если задача осталась.
        m_taskCombo->loadTasks(tasks);
        if (m_settings.expand)
            m_taskCombo->expandAllItems();
        if (initial || !m_taskCombo->selectedTask())
            m_taskCombo->selectFirstTask();
    });
}

void MainWindow::showCommandEditor()
{
    // Редактор сам сохраняет задачи («Применить», «Ok», вопрос при закрытии), поэтому
    // список перечитывается при любом закрытии окна.
    const int defaultTimeout = m_data->section(QStringLiteral("ssh")).value(QStringLiteral("command_timeout")).toInt(30);
    CommandEditorDialog dialog(m_connection, m_commandTasks, defaultTimeout, m_settings.expand, this);
    dialog.exec();
    loadCommands(false);
}

bool MainWindow::commandRunning() const
{
    return m_jobs->isRunning();
}

bool MainWindow::rejectIfCommandRunning()
{
    if (commandRunning()) {
        QMessageBox::critical(this, QStringLiteral("Предупреждение"),
                              QStringLiteral("Задача уже запущена. Отмените ее, чтобы запустить новую."));
        return true;
    }
    return false;
}

void MainWindow::onExecuteClicked()
{
    const std::optional<QJsonObject> task = m_taskCombo->selectedTask();
    if (!task)
        return;
    if (rejectIfCommandRunning())
        return;
    executeCommand(m_list->allIids(), *task);
}

void MainWindow::onTaskFromList(const QStringList &iids, const QJsonObject &task)
{
    // ПКМ по хосту или выделенным хостам списка.
    if (rejectIfCommandRunning())
        return;
    executeCommand(iids, task);
}

void MainWindow::executeCommand(const QStringList &iids, const QJsonObject &task)
{
    if (iids.isEmpty()) {
        QMessageBox::information(this, QStringLiteral("Выполнение задачи"),
                                 QStringLiteral("Нет хостов для выполнения задачи. Отметьте хотя бы один хост в дереве."));
        return;
    }
    // Задача могла прийти не из проверенного списка (панель, старые данные).
    const QString error = taskError(task);
    if (!error.isEmpty()) {
        QString name = task.value(QStringLiteral("name")).toString();
        if (name.isEmpty())
            name = QStringLiteral("без имени");
        QMessageBox::critical(this, QStringLiteral("Выполнение задачи"),
                              QStringLiteral("Задача «%1» не может быть запущена: %2.\nИсправьте её в редакторе задач.")
                                  .arg(name, error));
        return;
    }
    QStringList parameters;
    for (const QJsonValue &value : task.value(QStringLiteral("params")).toArray())
        parameters.append(value.toString());
    QJsonObject params;
    if (!parameters.isEmpty()) {
        // Окно параметров без родителя.
        ParameterInputDialog dialog(parameters);
        if (dialog.exec() != QDialog::Accepted)
            return;
        params = dialog.data();
    }

    // Строки таблицы с именами и снимком путей хостов.
    const QHash<QString, QString> paths = m_tree->hostPaths();
    QHash<QString, QString> names;
    for (const CheckedHost &host : m_tree->checkedHosts())
        names.insert(host.iid, host.host.value(QStringLiteral("name")).toString());
    QList<ResultHost> rows;
    for (const QString &iid : iids) {
        QString name = names.value(iid);
        if (name.isEmpty()) {
            const QString path = paths.value(iid);
            name = path.section(QStringLiteral(" → "), -1);
        }
        rows.append({iid, name, paths.value(iid)});
    }
    m_results->clearResults();
    m_results->addInitialEntries(rows);

    QString name = task.value(QStringLiteral("name")).toString();
    if (name.isEmpty())
        name = QStringLiteral("Команда");
    const int count = static_cast<int>(iids.size());
    m_status->setStatus(QStringLiteral("⏳ %1: %2 %3…").arg(name).arg(count).arg(pluralHosts(count)),
                        QStringLiteral("busy"), {}, QStringLiteral("bulk"));
    m_abortButton->setEnabled(true);
    m_abortButton->setVisible(true);
    m_executeButton->setEnabled(false);
    m_executeButton->setVisible(false);
    m_commandExecuted = true;
    m_tray->setBusy(true);

    m_jobs->start(task, iids, params, [this](const ApiResult &result) {
        if (result.ok)
            return;
        // Ядро не запустило задание (занято другим клиентом, нет связи).
        onExecuteFinished();
        m_status->setStatus(QStringLiteral("❌ Ошибка выполнения: %1").arg(result.message), QStringLiteral("error"), {},
                            QStringLiteral("bulk"));
        QMessageBox::critical(this, QStringLiteral("Ошибка выполнения"),
                              QStringLiteral("Ошибка при выполнении команды:\n%1").arg(result.message));
    });
}

void MainWindow::onCommandAbortClicked()
{
    if (!m_jobs->isRunning()) {
        // Задания нет, а кнопка видна: снять зависшее состояние.
        if (m_commandExecuted) {
            onExecuteFinished();
            m_status->setStatus(QStringLiteral("Выполнение отменено"), QStringLiteral("idle"), {}, QStringLiteral("bulk"));
        }
        return;
    }
    m_results->markPendingAsCancelled();
    m_jobs->cancel();
}

void MainWindow::onExecuteFinished()
{
    if (!m_commandExecuted)
        return;
    m_commandExecuted = false;
    m_executeButton->setEnabled(true);
    m_executeButton->setVisible(true);
    m_abortButton->setEnabled(false);
    m_abortButton->setVisible(false);
    m_tray->setBusy(false);
}

void MainWindow::onJobFinished(bool cancelled)
{
    Q_UNUSED(cancelled);
    onExecuteFinished();
    const auto [total, ok, fail, aborted] = m_results->countResults();
    if (fail == 0 && aborted == 0) {
        m_status->setStatus(QStringLiteral("✅ Готово: %1/%2").arg(ok).arg(total), QStringLiteral("ok"), {},
                            QStringLiteral("bulk"));
    } else if (ok == 0 && fail > 0) {
        m_status->setStatus(QStringLiteral("❌ Ошибка: %1/%2").arg(fail).arg(total), QStringLiteral("error"), {},
                            QStringLiteral("bulk"));
    } else {
        QString message = QStringLiteral("⚠ Готово: %1/%2 успешно").arg(ok).arg(total);
        if (fail)
            message += QStringLiteral(", %1 %2").arg(fail).arg(pluralErrors(fail));
        if (aborted)
            message += QStringLiteral(", %1 отменено").arg(aborted);
        m_status->setStatus(message, fail ? QStringLiteral("error") : QStringLiteral("ok"), {}, QStringLiteral("bulk"));
    }
}

void MainWindow::showResultDialog(int row)
{
    if (row < 0 || row >= m_results->rowCount())
        return;
    const QString hostname = m_results->item(row, CommandResultTable::HostColumn)->text();
    const QString status = m_results->statusText(row);
    const QString iid = m_results->iidAt(row);
    const QTableWidgetItem *outputItem = m_results->item(row, CommandResultTable::OutputColumn);
    QString output = m_results->deviceOutput(iid);
    if (output.isEmpty())
        output = outputItem ? outputItem->text() : QString();
    if (output.isEmpty())
        output = QStringLiteral("Нет данных");
    // Живой вывод - только пока идёт задание.
    CommandResultDialog dialog(hostname, output, status, m_jobs->isRunning() ? m_jobs : nullptr, iid, this);
    dialog.exec();
}

void MainWindow::showCustomCommandDialog(const QStringList &iids)
{
    if (commandRunning()) {
        QMessageBox::information(this, QStringLiteral("Своя команда"),
                                 QStringLiteral("Задача уже выполняется. Дождитесь завершения или отмените её."));
        return;
    }
    // Хранилище живёт с окном: последний ввод возвращается при новом открытии.
    if (!m_customCommandStore)
        m_customCommandStore = std::make_unique<CustomCommandStore>();
    QHash<QString, CommandHost> known;
    for (const CheckedHost &host : m_tree->checkedHosts())
        known.insert(host.iid, {host.host.value(QStringLiteral("name")).toString(),
                                host.host.value(QStringLiteral("host")).toString()});
    QList<CommandHost> hosts;
    for (const QString &iid : iids)
        hosts.append(known.value(iid));
    const int defaultTimeout = m_data->section(QStringLiteral("ssh")).value(QStringLiteral("command_timeout")).toInt(30);
    CustomCommandDialog dialog(hosts, m_customCommandStore.get(), defaultTimeout, this);
    const bool accepted = dialog.exec() == QDialog::Accepted;
    const CustomCommand command = dialog.command();
    if (!accepted)
        return;
    // Состояние могло измениться, пока окно было открыто.
    if (commandRunning()) {
        QMessageBox::information(this, QStringLiteral("Своя команда"),
                                 QStringLiteral("Задача уже выполняется. Текст команды сохранён в окне, "
                                                "запустите её после завершения."));
        return;
    }
    executeCommand(iids, command.buildTask());
}

void MainWindow::showTaskInfo()
{
    const std::optional<QJsonObject> task = m_taskCombo->selectedTask();
    if (!task)
        return;
    BashViewerDialog dialog(this, taskInfoText(*task, 0));
    dialog.setWindowTitle(QStringLiteral("Информация о выбранной команде"));
    dialog.editor()->setReadOnly(true);
    dialog.exec();
}

// --- Файл > Задачи ---------------------------------------------------------------------------

void MainWindow::importCommandsFromFile()
{
    const QString path = QFileDialog::getOpenFileName(this, QStringLiteral("Импортировать задачи"), QString(),
                                                      QStringLiteral("JSON Files (*.json)"));
    if (path.isEmpty())
        return;
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        QMessageBox::critical(this, QStringLiteral("Ошибка импорта"),
                              QStringLiteral("Ошибка чтения файла: %1").arg(file.errorString()));
        return;
    }
    importCommandsContent(file.readAll(), path, false);
}

void MainWindow::importCommandsContent(const QByteArray &content, const QString &source, bool fromServer)
{
    // Превью и режим, затем импорт в задачи ядра.
    const QString text = QString::fromUtf8(content);
    m_connection->request(
        "POST", QStringLiteral("/commands/import-preview"), QJsonObject{{QStringLiteral("content"), text}}, {}, this,
        [this, text, source, fromServer](const ApiResult &preview) {
            if (!preview.ok) {
                if (fromServer)
                    m_status->setStatus(QStringLiteral("Готово"), QStringLiteral("idle"));
                QMessageBox::critical(this, QStringLiteral("Ошибка импорта"), preview.message);
                return;
            }
            const QJsonObject data = preview.object();
            CommandImportDialog dialog(data.value(QStringLiteral("stats")).toObject(),
                                       data.value(QStringLiteral("local_count")).toInt(), this);
            if (dialog.exec() != QDialog::Accepted) {
                if (fromServer)
                    m_status->setStatus(QStringLiteral("Готово"), QStringLiteral("idle"));
                return;
            }
            const QString mode = dialog.selectedMode();
            QJsonObject body{{QStringLiteral("content"), text}, {QStringLiteral("mode"), mode},
                             {QStringLiteral("source"), source}};
            const QJsonArray conflicts = data.value(QStringLiteral("conflicts")).toArray();
            if (mode == QLatin1String("merge") && !conflicts.isEmpty()) {
                CommandConflictDialog conflictDialog(conflicts, this);
                if (conflictDialog.exec() != QDialog::Accepted) {
                    if (fromServer)
                        m_status->setStatus(QStringLiteral("Готово"), QStringLiteral("idle"));
                    return;
                }
                body.insert(QStringLiteral("resolution"), conflictDialog.resolution());
            }
            m_connection->request("POST", QStringLiteral("/commands/import"), body, {}, this,
                                  [this, fromServer](const ApiResult &result) {
                                      if (!result.ok) {
                                          if (fromServer)
                                              m_status->setStatus(QStringLiteral("❌ %1").arg(result.message),
                                                                  QStringLiteral("error"));
                                          QMessageBox::critical(this, QStringLiteral("Ошибка импорта"), result.message);
                                          return;
                                      }
                                      const QString message = result.object().value(QStringLiteral("message")).toString();
                                      // Список задач перечитан, выбрана первая задача.
                                      loadCommands(true);
                                      if (fromServer)
                                          m_status->setStatus(QStringLiteral("✅ %1").arg(message), QStringLiteral("ok"));
                                      QMessageBox::information(this, QStringLiteral("Импорт задач"),
                                                               withImportWarnings(message, result.object()));
                                  });
        });
}

void MainWindow::importCommandsFromServer()
{
    m_status->setStatus(QStringLiteral("⏳ Загрузка команд с сервера…"), QStringLiteral("busy"));
    // Ядро ждёт ответа сервера до 15 с: срок запроса больше.
    m_connection->request(
        "POST", QStringLiteral("/commands/download"), QJsonValue(), {}, this,
        [this](const ApiResult &result) {
            const QJsonObject data = result.object();
            if (!result.ok || !data.value(QStringLiteral("success")).toBool()) {
                m_status->setStatus(QStringLiteral("❌ Ошибка загрузки команд"), QStringLiteral("error"));
                QMessageBox::critical(this, QStringLiteral("Ошибка"),
                                      result.ok ? data.value(QStringLiteral("message")).toString() : result.message);
                return;
            }
            const QJsonValue tasks = data.value(QStringLiteral("data"));
            const QByteArray content = tasks.isArray() ? QJsonDocument(tasks.toArray()).toJson()
                                                       : QJsonDocument(tasks.toObject()).toJson();
            importCommandsContent(content, QString(), true);
        },
        30'000);
}

void MainWindow::exportCommands(const QString &target)
{
    QString path = target;
    if (path.isEmpty()) {
        path = QFileDialog::getSaveFileName(this, QStringLiteral("Сохранить задачи"), QString(),
                                            QStringLiteral("JSON Files (*.json)"));
        if (path.isEmpty())
            return;  // отмена выбора файла не ошибка
    }
    m_connection->get(QStringLiteral("/commands-file"), this, [this, path](const ApiResult &result) {
        if (!result.ok) {
            m_status->setStatus(QStringLiteral("❌ %1").arg(result.message), QStringLiteral("error"));
            QMessageBox::critical(this, QStringLiteral("Ошибка"), result.message);
            return;
        }
        // Текстовый режим: в Windows переводы строк - CRLF.
        QSaveFile file(path);
        const bool ok = file.open(QIODevice::WriteOnly | QIODevice::Text) &&
                        file.write(result.object().value(QStringLiteral("text")).toString().toUtf8()) >= 0 &&
                        file.commit();
        if (!ok) {
            const QString message = QStringLiteral("Не удалось записать %1: %2").arg(path, file.errorString());
            m_status->setStatus(QStringLiteral("❌ %1").arg(message), QStringLiteral("error"));
            QMessageBox::critical(this, QStringLiteral("Ошибка"), message);
            return;
        }
        m_status->setStatus(QStringLiteral("✅ %1").arg(result.object().value(QStringLiteral("message")).toString()),
                            QStringLiteral("ok"));
    });
}

void MainWindow::saveCommands()
{
    m_connection->request("POST", QStringLiteral("/commands/save"), QJsonValue(), {}, this,
                          [this](const ApiResult &result) {
                              if (!result.ok) {
                                  m_status->setStatus(QStringLiteral("❌ %1").arg(result.message), QStringLiteral("error"));
                                  QMessageBox::critical(this, QStringLiteral("Ошибка"), result.message);
                                  return;
                              }
                              m_status->setStatus(QStringLiteral("✅ %1").arg(result.object().value(QStringLiteral("message")).toString()),
                                                  QStringLiteral("ok"));
                          });
}

// --- Свои панели -----------------------------------------------------------------------------

std::optional<QJsonObject> MainWindow::findTask(const QString &taskIid) const
{
    std::function<std::optional<QJsonObject>(const QJsonArray &)> walk =
        [&](const QJsonArray &items) -> std::optional<QJsonObject> {
        for (const QJsonValue &value : items) {
            const QJsonObject item = value.toObject();
            if (item.contains(QStringLiteral("name")) && item.contains(QStringLiteral("commands"))) {
                if (!taskIid.isEmpty() && item.value(QStringLiteral("iid")).toString() == taskIid)
                    return item;
            } else if (item.size() == 1) {
                if (auto found = walk(item.value(item.keys().first()).toArray()))
                    return found;
            }
        }
        return std::nullopt;
    };
    return walk(m_commandTasks);
}

std::pair<bool, QString> MainWindow::resolveTask(const QString &taskIid) const
{
    const std::optional<QJsonObject> task = findTask(taskIid);
    if (task)
        return {true, task->value(QStringLiteral("name")).toString()};
    return {false, QString()};
}

void MainWindow::loadCustomToolbars()
{
    m_connection->get(QStringLiteral("/custom-toolbar"), this, [this](const ApiResult &result) {
        if (!result.ok)
            return;
        *m_customPanels = panelsFromJson(result.object().value(QStringLiteral("panels")).toArray());
        rebuildCustomToolbars();
    });
}

QVariantMap MainWindow::customVisibilityMap() const
{
    return m_viewState.get(QStringLiteral("device_list_view"), QStringLiteral("custom_toolbars_visible")).toMap();
}

void MainWindow::rebuildCustomToolbars()
{
    // Виджеты исчезнувших панелей удаляются, новые добавляются.
    auto *layout = qobject_cast<QVBoxLayout *>(m_customToolbarsContainer->layout());
    QSet<QString> alive;
    for (const CustomToolbarPanel &panel : std::as_const(*m_customPanels))
        alive.insert(panel.iid);
    for (const QString &iid : m_customToolbars.keys()) {
        if (!alive.contains(iid)) {
            CustomCommandToolbar *toolbar = m_customToolbars.take(iid);
            layout->removeWidget(toolbar);
            toolbar->deleteLater();
        }
    }
    const QVariantMap visibility = customVisibilityMap();
    const TaskResolver resolver = [this](const QString &taskIid) { return resolveTask(taskIid); };
    for (const CustomToolbarPanel &panel : std::as_const(*m_customPanels)) {
        CustomCommandToolbar *toolbar = m_customToolbars.value(panel.iid);
        if (!toolbar) {
            toolbar = new CustomCommandToolbar(panel.iid, this);
            connect(toolbar, &CustomCommandToolbar::commandRequested, this, &MainWindow::onCustomToolbarCommand);
            connect(toolbar, &QWidget::customContextMenuRequested, this, [this] { showCustomToolbarsDialog(); });
            m_customToolbars.insert(panel.iid, toolbar);
            layout->addWidget(toolbar);
        }
        toolbar->rebuild(panel, resolver);
        toolbar->setVisible(visibility.value(panel.iid, true).toBool() && !panel.buttons.isEmpty());
    }
    rebuildCustomPanelsMenu();
    updateCustomToolbarsVisibility();
}

void MainWindow::rebuildCustomPanelsMenu()
{
    for (QAction *action : std::as_const(m_customPanelsMenuItems)) {
        m_panelsMenu->removeAction(action);
        action->deleteLater();
    }
    m_customPanelsMenuItems.clear();
    m_customToolbarActions.clear();
    const QVariantMap visibility = customVisibilityMap();
    for (const CustomToolbarPanel &panel : std::as_const(*m_customPanels)) {
        auto *action = new QAction(panel.name.isEmpty() ? QStringLiteral("Панель") : panel.name, this);
        action->setCheckable(true);
        action->setChecked(visibility.value(panel.iid, true).toBool());
        const QString iid = panel.iid;
        connect(action, &QAction::triggered, this, [this, iid] { toggleCustomToolbar(iid); });
        m_panelsMenu->insertAction(m_customizePanelsAction, action);
        m_customPanelsMenuItems.append(action);
        m_customToolbarActions.insert(panel.iid, action);
    }
    m_customPanelsSep->setVisible(!m_customPanels->isEmpty());
}

void MainWindow::toggleCustomToolbar(const QString &panelIid)
{
    QAction *action = m_customToolbarActions.value(panelIid);
    const bool visible = action ? action->isChecked() : true;
    QVariantMap visibility = customVisibilityMap();
    visibility.insert(panelIid, visible);
    m_viewState.set(QStringLiteral("device_list_view"), QStringLiteral("custom_toolbars_visible"), visibility);
    if (CustomCommandToolbar *toolbar = m_customToolbars.value(panelIid)) {
        // Пустая панель остаётся скрытой и с включённой галкой.
        bool hasButtons = true;
        for (const CustomToolbarPanel &panel : std::as_const(*m_customPanels))
            if (panel.iid == panelIid)
                hasButtons = !panel.buttons.isEmpty();
        toolbar->setVisible(visible && hasButtons);
    }
    updateCustomToolbarsVisibility();
}

void MainWindow::updateCustomToolbarsVisibility()
{
    // Контейнер виден, только если видна хотя бы одна панель (иначе его поле сдвигает список).
    bool any = false;
    for (CustomCommandToolbar *toolbar : std::as_const(m_customToolbars))
        any = any || !toolbar->isHidden();
    m_customToolbarsContainer->setVisible(any);
}

void MainWindow::showCustomToolbarsDialog()
{
    CustomToolbarsDialog dialog(
        m_connection, *m_customPanels, [this] { return m_commandTasks; },
        [this](const QString &taskIid) { return resolveTask(taskIid); }, this);
    // «Применить» перестраивает панели, не закрывая окна.
    connect(&dialog, &CustomToolbarsDialog::applied, this, [this](const QList<CustomToolbarPanel> &panels) {
        *m_customPanels = panels;
        rebuildCustomToolbars();
    });
    dialog.exec();
}

void MainWindow::onCustomToolbarCommand(const QString &taskIid)
{
    const std::optional<QJsonObject> task = findTask(taskIid);
    if (!task) {
        if (QMessageBox::warning(this, QStringLiteral("Панель"),
                                 QStringLiteral("Команда удалена или недоступна. Открыть редактор панелей?"),
                                 QMessageBox::Yes | QMessageBox::No) == QMessageBox::Yes)
            showCustomToolbarsDialog();
        return;
    }
    const QStringList iids = m_list->allIids();
    if (iids.isEmpty()) {
        QMessageBox::information(this, QStringLiteral("Панель"), QStringLiteral("Нет хостов в списке для выполнения."));
        return;
    }
    // Идущее задание не запускается второй раз.
    if (rejectIfCommandRunning())
        return;
    executeCommand(iids, *task);
}

// --- Закрытие --------------------------------------------------------------------------------

void MainWindow::quitApplication()
{
    m_quitting = true;
    saveViewState();
    // Окна с сеансом на хосте (удалённая запись) при выходе закрываются сразу.
    qApp->setProperty("dnoQuitting", true);
    QApplication::quit();
}

void MainWindow::closeEvent(QCloseEvent *event)
{
    saveViewState();
    if (!m_quitting && m_tray && m_tray->isActive()) {
        hide();
        m_tray->showMessage(QStringLiteral("DNO Tool"), QStringLiteral("Приложение свернуто в трей"));
        event->ignore();
        return;
    }
    event->accept();
    closeAllVncViewers();
    qApp->setProperty("dnoQuitting", true);
    QApplication::quit();
}


// --- Ноды ------------------------------------------------------------------------------------

void MainWindow::setShowNodes(bool show)
{
    m_tree->setShowNodes(show);
    m_viewState.set(QStringLiteral("main_window"), QStringLiteral("tree_show_nodes"), show);
    if (!show)
        m_tree->setNodeSections({});
    sendNodesVisibility();
}

void MainWindow::sendNodesVisibility()
{
    // Пока ноды не показаны ни в одном окне, ядро к ним не подключается.
    if (!m_connection->isConnected())
        return;
    const bool show = m_tree->showNodes();
    m_connection->request(QByteArrayLiteral("PUT"), QStringLiteral("/nodes/visibility"),
                          QJsonObject{{QStringLiteral("visible"), show}}, {}, this, [this](const ApiResult &) {
                              reloadNodeHosts();
                          });
}

void MainWindow::reloadNodeHosts()
{
    if (!m_tree->showNodes()) {
        m_tree->setNodeSections({});
        return;
    }
    m_connection->get(QStringLiteral("/nodes/hosts"), this, [this](const ApiResult &result) {
        if (!result.ok || !m_tree->showNodes())
            return;
        QList<NodeSection> sections;
        QSet<QString> reachable;
        m_nodeTitles.clear();
        for (const QJsonValue &value : result.object().value(QStringLiteral("nodes")).toArray()) {
            const QJsonObject node = value.toObject();
            NodeSection section;
            section.iid = node.value(QStringLiteral("iid")).toString();
            section.name = node.value(QStringLiteral("title")).toString();
            if (section.name.isEmpty())
                section.name = node.value(QStringLiteral("name")).toString(QStringLiteral("Нода"));
            section.online = node.value(QStringLiteral("online")).toBool();
            section.tree = node.value(QStringLiteral("tree")).toArray();
            if (section.online)
                reachable.insert(section.iid);
            m_nodeTitles.insert(section.iid, section.name);
            sections.append(section);
        }
        m_list->setReachableNodes(reachable);
        // Новые строки секций показаны все: отбор применяется заново.
        if (m_tree->setNodeSections(sections) && !m_filter->text().isEmpty())
            m_tree->applyFilter(m_filter->text());
    });
}

void MainWindow::hideNode(const QString &nodeIid)
{
    // Скрытие сохраняется в записи ноды («Отображение»), ключ доступа остаётся.
    m_connection->request(QByteArrayLiteral("PUT"), QStringLiteral("/nodes/%1").arg(nodeIid),
                          QJsonObject{{QStringLiteral("autoconnect"), false}}, {}, this, [this](const ApiResult &result) {
                              const QJsonObject data = result.object();
                              if (!result.ok || !data.value(QStringLiteral("ok")).toBool(true))
                                  QMessageBox::warning(this, QStringLiteral("Нода"),
                                                       result.ok ? data.value(QStringLiteral("message")).toString()
                                                                 : result.message);
                          });
}

void MainWindow::removeNode(const QString &nodeIid)
{
    const QString name = m_nodeTitles.value(nodeIid, nodeIid);
    if (QMessageBox::question(this, QStringLiteral("Удаление ноды"),
                              QStringLiteral("Удалить ноду «%1» из настроек?").arg(name),
                              QMessageBox::Yes | QMessageBox::No, QMessageBox::No)
        != QMessageBox::Yes)
        return;
    m_connection->request(QByteArrayLiteral("DELETE"), QStringLiteral("/nodes/%1").arg(nodeIid), {}, {}, this,
                          [this](const ApiResult &result) {
                              if (!result.ok)
                                  QMessageBox::warning(this, QStringLiteral("Нода"), result.message);
                          });
}

namespace {
// iid хоста на ноде из составного идентификатора «<iid хоста>@<iid ноды>».
QString nodeLocalIid(const QString &ref)
{
    const qsizetype at = ref.lastIndexOf(QLatin1Char('@'));
    return at > 0 ? ref.left(at) : ref;
}
} // namespace

void MainWindow::editNodeHost(const QString &nodeIid, const QJsonObject &host)
{
    // Хост правится на ноде-владельце; новое дерево нода присылает сама.
    auto *dialog = new DeviceEditDialog(m_data, host, this);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    const QString iid = nodeLocalIid(host.value(QStringLiteral("iid")).toString());
    connect(dialog, &DeviceEditDialog::submitted, this, [this, dialog, nodeIid, iid] {
        const QJsonObject changes = dialog->changes();
        if (changes.isEmpty()) {
            dialog->accept();
            return;
        }
        m_connection->request(QByteArrayLiteral("POST"), QStringLiteral("/nodes/%1/hosts").arg(nodeIid),
                              QJsonObject{{QStringLiteral("op"), QStringLiteral("update")},
                                          {QStringLiteral("iid"), iid},
                                          {QStringLiteral("device"), changes}},
                              {}, dialog, [dialog](const ApiResult &result) {
                                  dialog->setBusy(false);
                                  const QJsonObject data = result.object();
                                  if (result.ok && data.value(QStringLiteral("ok")).toBool())
                                      dialog->accept();
                                  else
                                      dialog->showError(result.ok ? data.value(QStringLiteral("message")).toString()
                                                                  : result.message);
                              });
    });
    dialog->open();
}

void MainWindow::deleteNodeHost(const QString &nodeIid, const QJsonObject &host)
{
    if (QMessageBox::question(this, QStringLiteral("Удаление хоста на ноде"),
                              QStringLiteral("Удалить хост «%1» (%2) с ноды «%3»?")
                                  .arg(host.value(QStringLiteral("name")).toString(),
                                       host.value(QStringLiteral("host")).toString(),
                                       m_nodeTitles.value(nodeIid, nodeIid)),
                              QMessageBox::Yes | QMessageBox::No, QMessageBox::No)
        != QMessageBox::Yes)
        return;
    m_connection->request(QByteArrayLiteral("POST"), QStringLiteral("/nodes/%1/hosts").arg(nodeIid),
                          QJsonObject{{QStringLiteral("op"), QStringLiteral("delete")},
                                      {QStringLiteral("iid"), nodeLocalIid(host.value(QStringLiteral("iid")).toString())}},
                          {}, this, [this](const ApiResult &result) {
                              const QJsonObject data = result.object();
                              if (result.ok && data.value(QStringLiteral("ok")).toBool())
                                  return;
                              QMessageBox::warning(this, QStringLiteral("Нода"),
                                                   result.ok ? data.value(QStringLiteral("message")).toString() : result.message);
                          });
}

} // namespace dno
