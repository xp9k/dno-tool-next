#pragma once

// Вкладка «Задачи» окна «Агенты хостов»: кнопка «Добавить…» (окно выбора хостов, задачи и того, когда выполнить:
// сейчас, один раз в заданное время или периодически), список: сверху запланированные и периодические задачи
// (расписания), под ними запуски (одна задача на нескольких агентах); ниже хосты выбранного запуска (у расписания -
// его последнего запуска) и вывод выбранного хоста. Данные: `GET /agents/runs`, `GET /agents/schedules`,
// `GET /agents/runs/{id}`, `GET /agents/jobs/{id}/output?since=`, события `agents.jobs`, `agents.schedules`,
// `commands.changed`. Параметры задачи спрашивает то же окно ввода, что и при обычном запуске; ядро требует значения
// всех.

#include "core/apiresult.h"

#include <QDialog>
#include <QHash>
#include <QSet>
#include <QJsonArray>
#include <QJsonObject>
#include <QWidget>

class QCheckBox;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QPushButton;
class QSplitter;
class QTableWidget;
class QTreeWidget;
class QTreeWidgetItem;

namespace dno {

class AgentWhenPanel;
class CoreConnection;

namespace agenttasks {
// Агенты, которым можно дать задачу: привязаны к хосту и с отметкой «выполняет задачи».
QJsonArray eligibleAgents(const QJsonArray &items);
// Состояние запуска и задания строкой для таблиц.
QString runStateText(const QString &state);
QString jobStateText(const QJsonObject &job);
QString jobNotice(const QJsonObject &job);
// Продолжительность «1 мин 05 с».
QString durationText(double seconds);
} // namespace agenttasks

// Окно «Добавить запуск»: хосты деревом (отмечаются только хосты с агентом, которому разрешены задачи) и дерево
// задач. Значения параметров выбранной задачи спрашивает вызывающий (`taskParams()` - описания).
class AgentRunDialog : public QDialog
{
    Q_OBJECT

public:
    AgentRunDialog(CoreConnection *connection, const QJsonArray &agents, QWidget *parent = nullptr);

    // Деревья `GET /hosts` и `GET /commands` (приходят сами; тесты задают их здесь).
    void populate(const QJsonArray &hostTree, const QJsonArray &taskTree);
    // Правка хостов готового запуска: задача задана (дерево задач скрыто), отмечены хосты запуска.
    void setFixedTask(const QString &taskName);
    void setPreset(const QStringList &agentIds);
    // Агенты, которых можно отметить в дереве (остальные хосты недоступны).
    QSet<QString> availableAgents() const;
    QStringList selectedAgents() const;
    // Окно расписания: панель под деревьями, подпись кнопки, задача и хосты (iid хостов) заранее.
    void addPanel(QWidget *panel);
    void setOkText(const QString &text);
    void setPresetTask(const QString &taskIid);
    void setPresetHosts(const QStringList &hostIids);
    // Хосты (iid) отмеченных и доступных для отметки агентов.
    QStringList selectedHosts() const;
    QSet<QString> availableHosts() const;
    QString taskIid() const;
    QString taskName() const;
    QStringList taskParams() const;

    QTreeWidget *hostTree() const { return m_hosts; }
    QTreeWidget *taskTree() const { return m_tasks; }
    QCheckBox *onlyAvailableCheck() const { return m_onlyAvailable; }
    QCheckBox *onlyOnlineCheck() const { return m_onlyOnline; }
    QLineEdit *hostSearch() const { return m_hostSearch; }
    QLineEdit *taskSearch() const { return m_taskSearch; }
    QPushButton *okButton() const { return m_ok; }
    QLabel *taskNote() const { return m_taskNote; }

private:
    void fillHosts(const QJsonArray &tree, QTreeWidgetItem *parent);
    void fillTasks(const QJsonArray &tree, QTreeWidgetItem *parent);
    void hostChecked(QTreeWidgetItem *item, int column);
    void applyFilter();
    void applyTaskFilter();
    void update();

    void applyPreset();
    void applyPresetTask();

    QHash<QString, QJsonObject> m_agents;
    QHash<QString, QString> m_hostByAgent;
    QStringList m_preset;
    QString m_presetTask;
    QString m_fixedTask;
    QWidget *m_taskPane = nullptr;
    QTreeWidget *m_hosts = nullptr;
    QTreeWidget *m_tasks = nullptr;
    QCheckBox *m_onlyAvailable = nullptr;
    QCheckBox *m_onlyOnline = nullptr;
    QLineEdit *m_hostSearch = nullptr;
    QLineEdit *m_taskSearch = nullptr;
    QLabel *m_taskNote = nullptr;
    QLabel *m_summary = nullptr;
    // Строка под деревьями (отбор хостов, подсказка задачи, число хостов): низ обоих деревьев на одной линии.
    QWidget *m_footer = nullptr;
    QPushButton *m_ok = nullptr;
};

class AgentTasksWidget : public QWidget
{
    Q_OBJECT

public:
    explicit AgentTasksWidget(CoreConnection *connection, QWidget *parent = nullptr);

    void reload();
    void handleEvent(const QString &type, const QJsonObject &data);
    // Агенты окна (`items` документа `GET /agents`).
    void setAgents(const QJsonArray &items);
    void setManageEnabled(bool enabled);
    // Без окон вопросов и сообщений (тесты).
    void setQuiet(bool quiet) { m_quiet = quiet; }

    // Запуск без окон выбора (тесты и кнопка после выбора): итог - сигнал started; waitMin 0 - без срока получения.
    void startTask(const QString &taskIid, const QStringList &agentIds, const QJsonObject &params, int waitMin = 0);
    // «Добавить…»: окно выбора хостов, задачи и времени, затем ввод параметров.
    void addRun();
    void cancelRun();
    void retryRun();
    // Удаляет выбранный запуск или расписание.
    void deleteRun();
    // Расписания (запланированные и периодические задачи): запрос без окон (пустой scheduleId - новое, итог - сигнал
    // scheduleSaved), окно правки выбранного, запуск сейчас, включение и выключение.
    void saveSchedule(const QString &scheduleId, const QJsonObject &body);
    void editSchedule();
    void runScheduleNow();
    void toggleSchedule();
    void selectSchedule(const QString &scheduleId);
    QString currentScheduleId() const { return m_scheduleId; }
    // Список по ответам `GET /agents/runs` и `GET /agents/schedules` (тесты задают его здесь).
    void fillList(const QJsonArray &runs, const QJsonArray &schedules);
    // Хосты запуска: окно правки (добавить и убрать) и удаление выбранного хоста.
    void editHosts();
    void removeSelectedHost();
    // Запрос правки хостов без окон (тесты и кнопки).
    void changeHosts(const QStringList &addAgents, const QStringList &removeJobs);
    void selectRun(const QString &runId);

    QTableWidget *runsTable() const { return m_runs; }
    // Хосты запуска деревом по папкам дерева хостов.
    QTreeWidget *jobsTree() const { return m_jobs; }
    // Задания запуска (job_id) в порядке дерева.
    QStringList jobIds() const;
    QPlainTextEdit *outputView() const { return m_output; }
    QPushButton *addButton() const { return m_add; }
    QPushButton *cancelButton() const { return m_cancel; }
    QCheckBox *wrapCheck() const { return m_wrap; }
    QPushButton *retryButton() const { return m_retry; }
    QPushButton *deleteButton() const { return m_delete; }
    QPushButton *editScheduleButton() const { return m_editSchedule; }
    QPushButton *runNowButton() const { return m_runNow; }
    QPushButton *toggleScheduleButton() const { return m_toggle; }
    QPushButton *editHostsButton() const { return m_editHosts; }
    QPushButton *removeHostButton() const { return m_removeHost; }
    QLabel *statusLabel() const { return m_status; }
    QString currentRunId() const { return m_runId; }

signals:
    void started(bool ok, const QString &message);
    void runLoaded(const QString &runId);
    void hostsChanged(bool ok, const QString &message);
    void outputLoaded(const QString &jobId);
    void scheduleSaved(bool ok, const QString &message);
    void scheduleRan(bool ok, const QString &message);

private:
    void loadRuns();
    void loadHosts();
    void fillRuns();
    void loadRun(const QString &runId);
    // Выбрана строка списка: запуск или расписание (показывается его последний запуск).
    void rowSelected();
    void showRun(const QString &runId);
    static QString skippedText(const QJsonArray &skipped);
    QJsonObject scheduleObject(const QString &scheduleId) const;
    // Окно выбора с панелью «Когда»: итог - тело запроса, пусто - отмена.
    void addUpdate();
    void createRun(AgentRunDialog &dialog);
    QJsonObject askRun(AgentRunDialog &dialog, AgentWhenPanel *panel, const QJsonObject &oldParams = QJsonObject(),
                       const QString &oldTask = QString(), const QStringList &oldHosts = QStringList());
    void fillJobs(const QJsonObject &run);
    void fitJobsWidth();
    void loadOutput(bool reset);
    void showStatus(const QString &text, bool error = false);
    void updateButtons();
    QString selectedJobId() const;
    // Подтверждение: убираемые выполняющиеся задания прерываются.
    bool confirmRemoval(const QStringList &jobIds);

    CoreConnection *m_connection;
    bool m_quiet = false;
    bool m_manage = true;
    QJsonArray m_agents;
    QString m_runId;
    QString m_jobId;
    // Выбранное расписание (m_runId - его последний запуск) и строка, которую выбрать после загрузки: «r:id» или «s:id».
    QString m_scheduleId;
    QString m_selectAfterLoad;
    QJsonArray m_runItems;
    QJsonArray m_schedules;
    int m_listToken = 0;
    QJsonObject m_runObject;
    qint64 m_outputSeq = 0;
    int m_runToken = 0;
    int m_outputToken = 0;

    QPushButton *m_add = nullptr;
    QTableWidget *m_runs = nullptr;
    QSplitter *m_split = nullptr;
    QTreeWidget *m_jobs = nullptr;
    QHash<QString, QStringList> m_hostFolders;
    QPushButton *m_editHosts = nullptr;
    QPushButton *m_removeHost = nullptr;
    QPlainTextEdit *m_output = nullptr;
    QLabel *m_jobNotice = nullptr;
    QLabel *m_outputNote = nullptr;
    QPushButton *m_cancel = nullptr;
    QPushButton *m_retry = nullptr;
    QPushButton *m_delete = nullptr;
    QPushButton *m_editSchedule = nullptr;
    QPushButton *m_runNow = nullptr;
    QPushButton *m_toggle = nullptr;
    QCheckBox *m_wrap = nullptr;
    QPushButton *m_copy = nullptr;
    QPushButton *m_save = nullptr;
    QLabel *m_status = nullptr;
};

} // namespace dno
