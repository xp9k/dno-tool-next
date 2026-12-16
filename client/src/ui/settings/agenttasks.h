#pragma once

// Вкладка «Задачи» окна «Агенты хостов»: кнопка «Добавить…» (окно выбора хостов и задачи), запуски (одна задача
// на нескольких агентах), под ними хосты выбранного запуска и вывод выбранного хоста. Данные: `GET /agents/runs`, `GET /agents/runs/{id}`, `GET /agents/jobs/{id}/output?since=`, события `agents.jobs`.
// Параметры задачи спрашивает то же окно ввода, что и при обычном запуске; ядро требует значения всех.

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

class CoreConnection;

namespace agenttasks {
// Агенты, которым можно дать задачу: привязаны к хосту и с отметкой «выполняет задачи».
QJsonArray eligibleAgents(const QJsonArray &items);
// Состояние запуска и задания строкой для таблиц.
QString runStateText(const QString &state);
QString jobStateText(const QJsonObject &job);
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

private:
    void fillHosts(const QJsonArray &tree, QTreeWidgetItem *parent);
    void fillTasks(const QJsonArray &tree, QTreeWidgetItem *parent);
    void hostChecked(QTreeWidgetItem *item, int column);
    void applyFilter();
    void applyTaskFilter();
    void update();

    void applyPreset();

    QHash<QString, QJsonObject> m_agents;
    QStringList m_preset;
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

    // Запуск без окон выбора (тесты и кнопка после выбора): итог - сигнал started.
    void startTask(const QString &taskIid, const QStringList &agentIds, const QJsonObject &params);
    // «Добавить…»: окно выбора хостов и задачи, затем ввод параметров.
    void addRun();
    void cancelRun();
    void retryRun();
    void deleteRun();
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
    QPushButton *editHostsButton() const { return m_editHosts; }
    QPushButton *removeHostButton() const { return m_removeHost; }
    QLabel *statusLabel() const { return m_status; }
    QString currentRunId() const { return m_runId; }

signals:
    void started(bool ok, const QString &message);
    void runLoaded(const QString &runId);
    void hostsChanged(bool ok, const QString &message);
    void outputLoaded(const QString &jobId);

private:
    void loadRuns();
    void loadHosts();
    void fillRuns(const QJsonArray &items);
    void loadRun(const QString &runId);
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
    QString m_selectAfterLoad;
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
    QLabel *m_outputNote = nullptr;
    QPushButton *m_cancel = nullptr;
    QPushButton *m_retry = nullptr;
    QPushButton *m_delete = nullptr;
    QCheckBox *m_wrap = nullptr;
    QPushButton *m_copy = nullptr;
    QPushButton *m_save = nullptr;
    QLabel *m_status = nullptr;
};

} // namespace dno
