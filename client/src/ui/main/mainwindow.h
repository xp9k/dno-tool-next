#pragma once

#include "core/coreconnection.h"
#include "ui/common/viewstate.h"

#include <QHash>
#include <QSet>
#include <QJsonArray>
#include <QJsonObject>
#include <QPointer>
#include <QVariantMap>
#include <QStringList>
#include <QTimer>
#include <QWidget>

#include <functional>
#include <memory>
#include <optional>
#include <utility>

class QAction;
class QFrame;
class QMenu;
class QLineEdit;
class QMenuBar;
class QSplitter;
class QToolButton;

namespace dno {

class SftpDialog;

class CommandResultTable;
class CoreData;
class DeviceListView;
class HostInfoStore;
class DeviceInfoDialog;
class PolkitEditorDialog;
class CoreSettingsDialog;
class KdeConfigDialog;
class RemoteRecordingDialog;
class PingerDialog;
class CamerasDialog;
class TopologyMapDialog;
class ResourceMonitorDialog;
class WebServerDialog;
class NodeSettingsDialog;
class AgentsDialog;
class AboutDialog;
class FFmpegDialog;
class DiagnosticsDialog;
class SnapshotsDialog;
class CloneWizardDialog;
class DiskToolsDialog;
class DeviceTreeToolbar;
class DeviceTreeView;
class FeatureToolbar;
class JobController;
class FeatureRunner;
class IPScannerDialog;
class StatusBarFrame;
class TaskComboBox;
class CustomCommandToolbar;
struct CustomToolbarPanel;
struct CustomCommandStore;
class TrayController;
class ViewToolbar;

// Настройки интерфейса из settings.json (только чтение, как предпочтения вида).
struct UiSettings {
    QString theme;
    QString iconTheme;
    bool kaomojiEnabled = true;
    // Раскрывать дерево и список задач при загрузке (config.app.expand).
    bool expand = false;
    QStringList hostCaptions{QStringLiteral("name")};
    // Мастер настройки при первом запуске (нет hosts.json и commands.json); тесты и
    // снимки его не открывают.
    bool firstRunWizard = false;
};
UiSettings readUiSettings();

// Главное окно (QWidget, не QMainWindow).
class MainWindow : public QWidget
{
    Q_OBJECT

public:
    MainWindow(CoreConnection *connection, const UiSettings &settings, QWidget *parent = nullptr);
    ~MainWindow() override;

    // Перезапуск программы (смена места хранения): новый процесс ждёт блокировку прежнего.
    void restartApplication();
    // Выбор системных данных не применён (нет прав): сообщение в строке состояния.
    void setStorageNotice(const QString &text);
    // Окно «Миграция»: перенос данных dno-tool или другой копии программы (в меню скрыто).
    void openMigration(bool modal);

    DeviceTreeView *tree() const { return m_tree; }
    DeviceListView *list() const { return m_list; }
    StatusBarFrame *statusFrame() const { return m_status; }
    QMenuBar *menuBar() const { return m_menuBar; }
    ViewToolbar *viewToolbar() const { return m_viewToolbar; }
    DeviceTreeToolbar *treeToolbar() const { return m_treeToolbar; }
    QLineEdit *filterEdit() const { return m_filter; }
    int revision() const { return m_revision; }
    QHash<QString, bool> statuses() const { return m_statuses; }
    TaskComboBox *taskCombo() const { return m_taskCombo; }
    CommandResultTable *resultTable() const { return m_results; }
    JobController *jobs() const { return m_jobs; }
    QToolButton *executeButton() const { return m_executeButton; }
    QToolButton *abortButton() const { return m_abortButton; }
    // Пройти по всем действиям меню (для тестов и проверки соответствия).
    QList<QAction *> menuActions() const;

    void reload();
    void addDevice(const QStringList &folder);
    void editHost(const QString &iid);
    void addIpRange(const QStringList &folder);
    void quitApplication();
    // Перечитать иконки всех действий и виджетов (смена темы иконок или оформления).
    void refreshIcons();
    CoreData *coreData() const { return m_data; }
    CoreConnection *connection() const { return m_connection; }

    // Пункты меню этапа A2 (открыты и для тестов).
    void importHostList();
    void importHostListFile(const QString &path);
    void importCompCab();
    void importCompCabFile(const QString &path);
    void exportHostList();
    void exportHostListFile(const QString &path);
    void showCredentials();
    void showSshKeys();
    void showConfig();
    // Окно «Настройки ядра»; page - CoreSettingsDialog::Page.
    void showCoreSettings(int page = 0);

    // Задачи (этап B).
    void loadCommands(bool initial);
    void showCommandEditor();
    void onExecuteClicked();
    void onCommandAbortClicked();
    // Запуск задачи на хостах.
    void executeCommand(const QStringList &iids, const QJsonObject &task);
    // Окно результата строки таблицы (двойной щелчок).
    void showResultDialog(int row);
    bool commandRunning() const;
    // «Своя команда» на хостах.
    void showCustomCommandDialog(const QStringList &iids);
    // «Информация о задаче».
    void showTaskInfo();
    // Свои панели (custom_toolbar): редактор и кнопки задач.
    void showCustomToolbarsDialog();
    // Настройки > Миниатюры экранов и Удалённое управление > Настройки VNC.
    void showThumbnailSettings();
    void showVncSettings();
    void showVeyonSettings();
    // Подменю «VNC» хоста: окно просмотра или управления, смена пароля, перезапуск.
    void handleVncAction(const QString &iid, const QString &action);
    // Функция Veyon (позже и «Управление»): параметры спрашиваются один раз на все хосты.
    // single - вызов из меню одного хоста (отчёт по адресу), иначе сводка по хостам.
    void runHostFeature(const QString &token, const QStringList &iids, bool single);
    // Функция из кнопки «Veyon» окна VNC (отправитель - окно): окна параметров и итог - в нём.
    void runViewerFeature(const QString &iid, const QString &token);
    // Окно Veyon просмотра или управления хостом.
    // «Открыть в терминале»: команда ssh от ядра, окно терминала запускает клиент.
    void openTerminal(const QString &iid);
    // Сведения о хостах: кнопка состава подсказки и отображение в списке.
    void applyHostInfoSetting();
    void syncTooltipMenu();
    void onTooltipFieldsChanged();
    QStringList tooltipFields() const;
    // «Помощь > Инструменты > Мастер настройки».
    void showSetupWizard();
    // Карточка устройства (двойной щелчок по хосту списка, меню хоста); одна на хост.
    DeviceInfoDialog *openDeviceInfo(const QString &iid);
    // «Редактор политик» хоста: из меню модально, тесты и снимки - без ожидания.
    PolkitEditorDialog *openPolkitEditor(const QString &iid, bool modal = true);
    KdeConfigDialog *openKdeConfig(const QString &iid, bool modal = true);
    RemoteRecordingDialog *openRemoteRecording(const QString &iid);
    PingerDialog *openPinger(bool modal = true);
    CamerasDialog *openCameras();
    TopologyMapDialog *openTopology();
    ResourceMonitorDialog *openResourceMonitor();
    WebServerDialog *openWebServer(bool modal = true);
    // «Настройки > Данные > Ноды».
    NodeSettingsDialog *openNodeSettings(bool modal = true);
    // «Агенты хостов»: одно окно, повторный вызов поднимает его.
    AgentsDialog *openAgents(bool modal = true);
    // «Помощь > О программе».
    AboutDialog *openAbout(bool modal = true);
    FFmpegDialog *openFFmpeg(bool modal = true);
    DiagnosticsDialog *openDiagnostics(bool modal = true);
    // «Диски и резервные копии»: первая страница - выбор инструмента и варианта (снимки ФС, папки
    // пользователей, клонирование разделов с хоста на хосты, в образ, из образа); окно одно.
    DiskToolsDialog *openDiskTools(bool modal = false);
    // То же окно сразу с инструментом: снимки / и /home; мастер клонирования с хоста на хосты.
    SnapshotsDialog *openSnapshots();
    CloneWizardDialog *openCloneWizard();
    // «Обмен файлами»: модальное окно SFTP-командера; события sftp.* и terminal.* - ему.
    // modal = false - окно без ожидания (снимок окна): удаляется при закрытии.
    void openSftp(const QString &iid, bool modal = true);
    QList<QPointer<SftpDialog>> sftpDialogs() const { return m_sftpDialogs; }
    void openVeyonAccess(const QString &iid, const QString &mode);
    // Экран хоста ноды в браузере на веб-сервере ноды (ссылка с токеном от ноды).
    void openNodeViewer(const QString &iid, bool view, const QString &title);
    // Ноды первым уровнем дерева (переключатель «Ноды»): видимость для ядра, секции нод.
    void setShowNodes(bool show);
    void reloadNodeHosts();
    void editNodeHost(const QString &nodeIid, const QJsonObject &host);
    void deleteNodeHost(const QString &nodeIid, const QJsonObject &host);
    void hideNode(const QString &nodeIid);
    void removeNode(const QString &nodeIid);
    // Доступность Veyon оператора (панель Veyon, подменю хоста); refresh - сбросить кэш ядра.
    void refreshVeyonStatus();
    bool veyonAvailable() const { return m_veyonAvailable; }
    FeatureRunner *featureRunner() const { return m_features; }
    // Файл > Задачи.
    void importCommandsFromFile();
    void importCommandsContent(const QByteArray &content, const QString &source, bool fromServer);
    void importCommandsFromServer();
    void exportCommands(const QString &path = {});
    void saveCommands();
    void loadCustomToolbars();
    void onCustomToolbarCommand(const QString &taskIid);
    QHash<QString, CustomCommandToolbar *> customToolbars() const { return m_customToolbars; }
    QFrame *customToolbarsContainer() const { return m_customToolbarsContainer; }
    QAction *customizePanelsAction() const { return m_customizePanelsAction; }
    QList<QAction *> customPanelActions() const { return m_customPanelsMenuItems; }
    QAction *customCommandAction() const { return m_customCommandAction; }
    QToolButton *infoButton() const { return m_infoButton; }
    // Инструменты > Сканер хостов: одно окно, переживает закрытие.
    void showScannerDialog();
    IPScannerDialog *scannerDialog() const { return m_scannerDialog; }
    // Отмеченные хосты сканера: в выделенную папку (иначе в корень), с выбором дубликатов.
    void importScannerDevices(const QList<QJsonObject> &devices);

protected:
    void closeEvent(QCloseEvent *event) override;

private:
    void setupMenu();
    void setupTree(QFrame *frame);
    void setupCommandPanel(QFrame *frame);
    QFrame *setupList();
    void setupResultTable();
    void restoreViewState();
    void saveViewState();
    void applyToolbarVisibility();

    void onHosts(const ApiResult &result);
    void onEvent(const QJsonObject &event);
    void onState(CoreConnection::State state, const QString &text);    void onCheckedChanged();
    void pushSubscription();
    void sendNodesVisibility();
    // Хосты списка и ширина плитки для миниатюр ядра (пустой список - режим выключен).
    void pushThumbnailSubscription();
    struct SubscriptionQueue {
        bool inFlight = false;
        bool pending = false;
    };
    void sendSubscription(SubscriptionQueue &queue, const QString &path, const std::function<QJsonObject()> &body);
    // Сведения о хостах при пинге: параметр этого пользователя, ядру сообщается подпиской потока событий.
    void pushHostInfoSubscription();
    SubscriptionQueue m_hostInfoQueue;
    QHash<QString, QString> m_hostInfoErrors;  // последняя показанная ошибка сбора сведений по iid
    std::optional<QJsonObject> m_hostInfoSent;
    SubscriptionQueue m_statusQueue;
    SubscriptionQueue m_thumbnailQueue;
    // Стиль, правило «только в сети» и готовность источника миниатюр из ядра.
    void loadThumbnailSettings();
    // Записать дерево (PUT /hosts/tree); onSaved - после успешной записи.
    void saveTree(const std::function<void()> &onSaved = {});
    void updateIdleText();
    void showStatus(const QString &text, const QString &state);
    void showFirstRunWizard();
    void showWizardIfNoData();
    void applyCoreSettings();
    bool rejectIfCommandRunning();
    std::pair<bool, QString> resolveTask(const QString &taskIid) const;
    std::optional<QJsonObject> findTask(const QString &taskIid) const;
    void rebuildCustomToolbars();
    void rebuildCustomPanelsMenu();
    void toggleCustomToolbar(const QString &panelIid);
    void updateCustomToolbarsVisibility();
    QVariantMap customVisibilityMap() const;
    void onTaskFromList(const QStringList &iids, const QJsonObject &task);
    void onExecuteFinished();
    void onJobFinished(bool cancelled);

    CoreConnection *m_connection;
    CoreData *m_data;
    UiSettings m_settings;
    ViewState m_viewState;

    QMenuBar *m_menuBar = nullptr;
    QSplitter *m_splitter = nullptr;
    QSplitter *m_rightSplitter = nullptr;
    DeviceTreeToolbar *m_treeToolbar = nullptr;
    QLineEdit *m_filter = nullptr;
    DeviceTreeView *m_tree = nullptr;
    TaskComboBox *m_taskCombo = nullptr;
    QToolButton *m_infoButton = nullptr;
    QToolButton *m_abortButton = nullptr;
    QToolButton *m_executeButton = nullptr;
    ViewToolbar *m_viewToolbar = nullptr;
    FeatureToolbar *m_veyonToolbar = nullptr;
    FeatureToolbar *m_controlToolbar = nullptr;
    QFrame *m_veyonLeftSep = nullptr;
    QFrame *m_veyonRightSep = nullptr;
    DeviceListView *m_list = nullptr;
    HostInfoStore *m_hostInfo = nullptr;
    QFrame *m_resultFrame = nullptr;
    CommandResultTable *m_results = nullptr;
    StatusBarFrame *m_status = nullptr;
    TrayController *m_tray = nullptr;
    JobController *m_jobs = nullptr;
    FeatureRunner *m_features = nullptr;
    IPScannerDialog *m_scannerDialog = nullptr;
    QList<QPointer<SftpDialog>> m_sftpDialogs;
    QHash<QString, QPointer<DeviceInfoDialog>> m_deviceInfo;
    QPointer<PolkitEditorDialog> m_polkit;
    QPointer<KdeConfigDialog> m_kde;
    QList<QPointer<RemoteRecordingDialog>> m_recordings;
    QPointer<PingerDialog> m_pinger;
    QPointer<CamerasDialog> m_cameras;
    QPointer<TopologyMapDialog> m_topology;
    QPointer<ResourceMonitorDialog> m_resourceMonitor;
    QPointer<WebServerDialog> m_webServer;
    QPointer<AgentsDialog> m_agents;
    QPointer<CoreSettingsDialog> m_coreSettings;
    // Предупреждения о занятом порте веб-сервера и ноды, уже показанные в строке состояния.
    QSet<QString> m_portWarnings;
    QPointer<FFmpegDialog> m_ffmpeg;
    QPointer<DiagnosticsDialog> m_diagnostics;
    QPointer<DiskToolsDialog> m_diskTools;
    bool m_veyonAvailable = false;
    QTimer m_veyonStatusTimer;
    QAction *m_customCommandAction = nullptr;
    QJsonArray m_commandTasks;
    QFrame *m_customToolbarsContainer = nullptr;
    QHash<QString, CustomCommandToolbar *> m_customToolbars;
    std::unique_ptr<QList<CustomToolbarPanel>> m_customPanels;
    QMenu *m_panelsMenu = nullptr;
    QAction *m_customPanelsSep = nullptr;
    QAction *m_customizePanelsAction = nullptr;
    QHash<QString, QAction *> m_customToolbarActions;
    QList<QAction *> m_customPanelsMenuItems;
    // Последний ввод окна «Своя команда» живёт с главным окном.
    std::unique_ptr<CustomCommandStore> m_customCommandStore;

    QAction *m_viewToolbarAction = nullptr;
    QAction *m_veyonToolbarAction = nullptr;
    QAction *m_controlToolbarAction = nullptr;
    QAction *m_resultsAction = nullptr;

    QTimer m_filterTimer;
    QTimer m_reloadTimer;
    QTimer m_nodesTimer;
    QHash<QString, QString> m_nodeTitles;
    int m_revision = -1;
    bool m_reloadPending = false;
    bool m_firstLoad = true;
    bool m_uncheckOnReload = false;
    bool m_quitting = false;
    bool m_restarting = false;
    // Кнопки в состоянии выполнения.
    bool m_commandExecuted = false;
    bool m_commandsLoaded = false;
    QString m_commandsError;
    QHash<QString, bool> m_statuses;
};

} // namespace dno
