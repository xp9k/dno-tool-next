#pragma once

// «Редактор разделов»: разметка дисков одного хоста по SSH. Слева дерево хостов с радиокнопками
// (выбор хоста запускает анализ разметки), справа полосы дисков и таблица разделов, панель действий
// (создать, удалить, изменить размер и переместить, форматировать, метка ФС, имя, тип и флаги
// раздела, новый UUID, проверка ФС, новая таблица, подключить и отключить) и очередь операций.
// Операции копятся в очереди и показываются на полосах сразу: каждую проверяет ядро на разметке
// после предыдущих (POST /partitions/preview), «Применить» выполняет очередь на хосте
// (/partitions/runs, события partitions.*). Подключение и отключение выполняются сразу.
// «Загрузка EFI» открывает окно записей загрузки UEFI хоста (EfiBootDialog).
// Край раздела на полосе тянется мышью: отпускание добавляет в очередь «Размер и место» (resize).
// «Восстановить из образа» (RestoreImageDialog) разворачивает раздел образа .dnoimg на выбранный раздел
// или в свободное место, а на выбранный диск - диск образа целиком, запуском клонирования из образа
// (/clone/runs, события clone.*): выполняется сразу, как подключение, и только с пустой очередью; в
// конце разметка читается заново. «Сохранить в образ» сохраняет выбранный раздел или диск целиком.
// «Режим обслуживания» перезапускает хост в среду из памяти (агент ядра, action agent_enter): диски там
// не подключены, поэтому доступны все действия; плашка над панелью показывает режим и возвращает хост
// в систему (agent_leave) или выключает его (agent_poweroff, только DNO Recovery). Обе кнопки работают при любом
// виде загрузки Recovery: диски ручного Recovery ведёт консоль хоста, питание - и программа. Состояние
// режима - событие partitions.agent и GET /partitions/agents.
// Поле «Выполнить» выбирает, где выполнить очередь: на работающей системе или заданием DNO Recovery
// (action recovery_job: хост перезагружается в Recovery, выполняет очередь без связи с окном и
// возвращается в систему; проверка очереди - preview с mode=recovery). Ход и итог задания - события
// partitions.agent и partitions.job; плашка показывает состояние хоста в Recovery. «Журналы DNO
// Recovery на хосте» - журналы заданий ядра и журналы сеансов на разделе EFI хоста.
// Вид окна - раздел [ui.partition_editor] config.conf.

#include "ui/tools/efiboot.h"
#include "ui/tools/partitionbar.h"

#include <QDialog>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QPointer>
#include <QStringList>

class QAction;
class QComboBox;
class QMenu;
class QLabel;
class QLineEdit;
class QListWidget;
class QPlainTextEdit;
class QProgressBar;
class QPushButton;
class QSettings;
class QSplitter;
class QTabWidget;
class QTimer;
class QToolBar;
class QToolButton;
class QScrollArea;
class QTreeWidget;
class QTreeWidgetItem;

namespace dno {

class CoreConnection;
class DeviceTreeView;
class HintLabel;
class RecoveryLogsDialog;

class PartitionEditorDialog : public QDialog
{
    Q_OBJECT

public:
    enum Column { NameColumn = 0, FsColumn, LabelColumn, SizeColumn, UsedColumn, MountColumn, TypeColumn, FlagsColumn,
                  ColumnCount };
    enum Action { CreateAction = 0, DeleteAction, ResizeAction, FormatAction, LabelAction, NameAction, TypeAction,
                  UuidAction, CheckAction, MountAction, UnmountAction, TableAction, UndoAction, ClearAction, ApplyAction,
                  RefreshAction, EfiAction, AgentAction, MoveAction, RestoreAction, SaveImageAction, ActionCount };
    static constexpr int KeyRole = Qt::UserRole + 80;
    static constexpr qint64 Mib = 1024 * 1024;

    PartitionEditorDialog(CoreConnection *connection, const QJsonArray &tree, QWidget *parent = nullptr,
                          bool recoveryOnly = false);

    void handleEvent(const QString &type, const QJsonObject &data);
    // Окно внутри другого окна («Диски и резервные копии»): дочерний виджет, кнопки «Закрыть» нет.
    void setEmbedded();

    DeviceTreeView *hostTree() const { return m_hosts; }
    PartitionBarWidget *bar() const { return m_bar; }
    QTreeWidget *table() const { return m_table; }
    QListWidget *queue() const { return m_queue; }
    QPlainTextEdit *log() const { return m_log; }
    QTabWidget *tabs() const { return m_tabs; }
    QAction *action(Action action) const { return m_actions.value(action); }
    QLabel *status() const { return m_status; }
    QLabel *title() const { return m_title; }

    QString hostIid() const { return m_iid; }
    QJsonArray operations() const { return m_ops; }
    QJsonObject previewData() const { return m_preview; }
    bool isRunning() const { return !m_runId.isEmpty(); }
    QString runAction() const { return m_runAction; }

    // Анализ и разметка после очереди без ядра (тесты, снимки руководства).
    void applyInspect(const QString &iid, const QJsonObject &inspect, const QString &fingerprint);
    void applyPreview(const QJsonObject &preview);
    // Очередь: операция в конец (ядро проверяет всю очередь), отменить последнюю, очистить.
    void addOperation(const QJsonObject &op);
    void undoOperation();
    void clearOperations();

    // Выбранная строка: "disk:<путь>", ключ раздела или "free:<диск>:<начало>".
    QString selectedKey() const;
    void selectKey(const QString &key);
    // Данные выбранного (из разметки после очереди).
    QJsonObject selectedPartition() const;
    QJsonObject selectedFree() const;
    QJsonObject diskOf(const QString &key) const;

    bool startInspect();
    // Очередь на хост без вопроса (его задаёт «Применить»).
    bool startApply();
    bool startMount(bool unmount, const QString &device, const QString &point = {}, bool force = false);
    // Восстановление из образа: тело запуска клонирования (RestoreImageDialog::runBody) без run_id.
    bool startRestore(const QJsonObject &body);
    // Восстановление диска из образа заданием DNO Recovery (restore - RestoreImageDialog::recoveryRestore).
    bool startRestoreJob(const QJsonObject &restore);
    // Сохранение раздела в образ: файл на компьютере ядра (запуск клонирования save_image); ключ
    // "disk:<путь>" - диск целиком (все разделы и таблица в описании образа).
    bool startSaveImage(const QString &key, const QString &path);
    // Имя файла образа для раздела по умолчанию (хост, устройство и назначение, время).
    QString suggestedImageName(const QJsonObject &part) const;
    // Имя файла образа диска целиком («хост_sda-disk_дата_время.dnoimg»).
    QString suggestedDiskImageName(const QJsonObject &disk) const;

    // Новый номер раздела очереди (id операции create).
    QString nextId();

    // Окно «Загрузка EFI» отмеченного хоста (записи читаются сразу); события partitions.* окно получает
    // через handleEvent редактора.
    EfiBootDialog *openEfiBoot();
    EfiBootDialog *efiDialog() const { return m_efiDialog; }

    // Режим обслуживания: сеанс агента хоста (событие partitions.agent), запуск входа и возврата без вопроса.
    QJsonObject agentOf(const QString &iid) const { return m_agents.value(iid); }
    void applyAgent(const QJsonObject &data);
    bool startAgent(bool leave, const QString &method = {}, bool installKexec = false);
    QWidget *agentBar() const { return m_agentBar; }
    QLabel *agentText() const { return m_agentText; }

    // Где выполнить очередь: на работающей системе или заданием DNO Recovery (с перезагрузкой хоста).
    enum RunMode { SystemMode = 0, RecoveryMode };
    RunMode runMode() const;
    // Очередь выполняется заданием DNO Recovery: выбран режим «В DNO Recovery» или это окно Recovery, а сеанса
    // Recovery у хоста нет (хост в системе).
    bool jobMode() const;
    void setRunMode(RunMode mode);
    QComboBox *modeBox() const { return m_mode; }
    // Задание DNO Recovery: очередь на хост без вопроса (его задаёт «Применить»).
    bool startJob();
    // Последнее задание хоста (GET /partitions/jobs, событие partitions.job); lines - новые строки журнала.
    QJsonObject jobOf(const QString &iid) const { return m_jobs.value(iid); }
    void applyJob(const QJsonObject &job, const QStringList &lines = {}, bool replaced = false);
    // Окно журналов и копий DNO Recovery выбранного хоста: просмотр и удаление.
    RecoveryLogsDialog *openRecoveryLogs();
    QAction *recoveryLogsAction() const { return m_logsAction; }
    QPushButton *agentLeaveButton() const { return m_agentLeave; }
    QPushButton *agentPoweroffButton() const { return m_agentPoweroff; }
    QAction *screenAction() const { return m_screenAction; }

signals:
    void runningChanged(bool running);

public slots:
    void reject() override;

protected:
    void closeEvent(QCloseEvent *event) override;

private:
    QWidget *buildRight();
    QAction *makeAction(Action id, const QString &text, const char *icon, const QString &tip);
    void hostChanged();
    void requestPreview();
    void rebuild();
    void fitBars();
    void refreshSelection();
    void updateActions();
    void setRunning(const QString &runId, const QString &action);
    void onFinished(const QJsonObject &data);
    void appendLog(const QString &text);
    void showMenu(const QPoint &globalPos);
    bool confirmClose();
    void saveState();

    void createPartition();
    void deletePartition();
    void resizePartition();
    void formatPartition();
    void editLabel();
    void editName();
    void editTypeFlags();
    void newUuid();
    void checkPartition();
    void moveFolder();
    void restoreImage();
    void saveImage();
    void restoreFinished(const QJsonObject &data);
    void mountPartition();
    void unmountPartition();
    void newTable();
    void applyQueue();
    void enterAgent();
    void runRecovery(QAction *item);
    bool recoveryReady() const;
    void leaveAgent();
    void poweroffAgent();
    // Запуск agent_enter, agent_leave или agent_poweroff выбранного хоста.
    void postAgent(QJsonObject body, const QString &status);
    void updateAgentBar();
    void loadJobs();
    void startRecoveryCheck();
    void acknowledgeJob(const QJsonObject &job);

    CoreConnection *m_connection;
    const bool m_recoveryOnly;
    // Папка хранилища образов ядра (GET /clone/images/store).
    QString m_storeDir;
    QWidget *m_recoveryEntry = nullptr;
    // Экран хоста по VNC через ядро: на порту VNC хоста отвечает то, что сейчас на нём
    // (система, консоль DNO Recovery или установщик).
    QAction *m_screenAction = nullptr;
    void openScreen();
    QSettings *m_settings = nullptr;
    QSplitter *m_split = nullptr;
    QSplitter *m_vsplit = nullptr;
    DeviceTreeView *m_hosts = nullptr;
    QLineEdit *m_search = nullptr;
    QLabel *m_title = nullptr;
    QToolBar *m_toolbar = nullptr;
    QToolButton *m_refreshButton = nullptr;
    QMenu *m_recoveryMenu = nullptr;
    QScrollArea *m_barScroll = nullptr;
    QList<QPair<QAction *, QList<QAction *>>> m_groups;  // кнопки-меню панели и их пункты
    QProgressBar *m_progress = nullptr;
    PartitionBarWidget *m_bar = nullptr;
    QTreeWidget *m_table = nullptr;
    HintLabel *m_hint = nullptr;
    QTabWidget *m_tabs = nullptr;
    QListWidget *m_queue = nullptr;
    QPlainTextEdit *m_log = nullptr;
    QLabel *m_status = nullptr;
    QWidget *m_closeRow = nullptr;
    QTimer *m_hostTimer = nullptr;
    QHash<int, QAction *> m_actions;
    QHash<QString, QString> m_names;
    QList<PartitionDisk> m_barDisks;

    QString m_iid;
    QJsonObject m_inspect;
    QString m_fingerprint;
    QJsonObject m_preview;
    QJsonArray m_ops;
    QString m_selected;
    QString m_runId;
    QString m_runAction;
    QJsonObject m_runBody;
    QString m_consoleForJob;  // хост задания восстановления: открыть экран консоли Recovery при подключении
    QString m_restoreError;  // последняя ошибка цели при восстановлении из образа
    QString m_restorePhase;
    int m_previewSeq = 0;
    int m_nextId = 1;
    bool m_syncing = false;
    bool m_embedded = false;
    QPointer<EfiBootDialog> m_efiDialog;
    QHash<QString, QJsonObject> m_agents;
    QWidget *m_agentBar = nullptr;
    QLabel *m_agentText = nullptr;
    QPushButton *m_agentLeave = nullptr;
    QPushButton *m_agentPoweroff = nullptr;
    QComboBox *m_mode = nullptr;
    QAction *m_logsAction = nullptr;
    QHash<QString, QJsonObject> m_jobs;
    QStringList m_recoveryChecked;  // хосты, где проверка Recovery для задания уже запускалась
};

} // namespace dno
