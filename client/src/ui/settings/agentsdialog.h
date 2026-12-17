#pragma once

// «Агенты хостов»: агенты, которые сами присылают ядру сведения о хостах (core/agents/), и сервер,
// который их принимает. Вкладка «Агенты» - список, одобрение с привязкой к хосту или созданием хоста,
// отклонение, «Забыть», удаление с хоста; вкладка «Задачи» - запуск задач на агентах и их результаты
// (`ui/settings/agenttasks.*`); вкладка «Сервер» - приём, порт, такт отчётов, адрес ядра,
// ключ ручной установки и пакет dno-agent. Данные - `GET /agents`, затем события
// `agents.changed`, `agents.server`, `hosts.changed` и перечитывание.

#include "core/apiresult.h"

#include <QDialog>
#include <QJsonArray>
#include <QJsonObject>
#include <QString>

class QCheckBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QSpinBox;
class QToolButton;
class QTabWidget;
class QTableWidget;

namespace dno {

class AgentTasksWidget;
class CoreConnection;

namespace agents {
// Хост дерева для выбора привязки.
struct HostChoice {
    QString iid;
    QString name;
    QString host;
    QStringList folder;
};
// Хосты дерева `GET /hosts` (узлы {kind: folder, name, children} и {kind: host, host}) списком, с путём папки.
QList<HostChoice> flattenHosts(const QJsonArray &tree, const QStringList &folder = {});
// Состояние агента строкой: «Ожидает одобрения», «На связи», «Нет связи 5 мин» и т. п.
QString stateText(const QJsonObject &item, double now);
// Подпись причины совпадения подсказки привязки.
QString reasonText(const QString &reason);
// Подсказки ячеек строки агента по столбцам AgentsDialog::Column; hostPath - путь хоста по дереву или пусто.
QStringList cellToolTips(const QJsonObject &item, const QString &hostPath);
} // namespace agents

class AgentsDialog : public QDialog
{
    Q_OBJECT

public:
    enum Column { ColHost, ColMachine, ColState, ColAddress, ColVersion, ColNote, ColCount };

    explicit AgentsDialog(CoreConnection *connection, QWidget *parent = nullptr);

    void handleEvent(const QString &type, const QJsonObject &data);
    void reload();

    bool isLoaded() const { return m_loaded; }
    QTabWidget *tabs() const { return m_tabs; }
    QTableWidget *table() const { return m_table; }
    // Инструкция ручной установки агента (HTML).
    static QString manualInstallText();
    QToolButton *manualHelpButton() const { return m_manualHelp; }
    AgentTasksWidget *tasksTab() const { return m_tasks; }
    QCheckBox *showAll() const { return m_showAll; }
    QLineEdit *searchEdit() const { return m_search; }
    QLabel *errorLabel() const { return m_error; }
    QLabel *serverStatus() const { return m_serverStatus; }
    QPushButton *toggleButton() const { return m_toggle; }
    QCheckBox *enabledCheck() const { return m_enabled; }
    QSpinBox *portSpin() const { return m_port; }
    QSpinBox *intervalSpin() const { return m_interval; }
    QLineEdit *addressEdit() const { return m_address; }
    QLineEdit *enrollKeyEdit() const { return m_enrollKey; }
    QPushButton *saveButton() const { return m_save; }
    QPushButton *approveButton() const { return m_approveButton; }
    QJsonArray items() const { return m_items; }
    QList<agents::HostChoice> hostChoices() const { return m_hosts; }

    // Действия над агентом (тесты и кнопки). approve: host_iid или пустой и createName - создать хост.
    void approve(const QString &agentId, const QString &hostIid, const QString &createName = QString(),
                 bool replace = false);
    void reject(const QString &agentId);
    void forget(const QString &agentId);
    void saveSettings();
    void toggleServer();
    // Без окон вопросов и сообщений (тесты): итог - сигнал и строка ошибки.
    void setQuiet(bool quiet) { m_quiet = quiet; }

signals:
    void loaded();
    void operationFinished(bool ok, const QString &message);

private:
    QWidget *buildAgentsTab();
    QWidget *buildServerTab();
    void applyDocument(const QJsonObject &document);
    void fillTable();
    void updateServer(const QJsonObject &status);
    void updateButtons();
    QJsonObject selectedItem() const;
    void approveSelected();
    void uninstallSelected();
    void loadEnrollKey();
    void regenerateKey();
    // Окно с пошаговой инструкцией ручной установки (кнопка «Как установить» вкладки «Сервер»).
    void showManualInstall();
    void saveScript();
    void finishOperation(const ApiResult &result, const QString &done);
    bool confirm(const QString &title, const QString &text);

    CoreConnection *m_connection;
    bool m_loaded = false;
    bool m_quiet = false;
    bool m_running = false;
    bool m_settingsDirty = false;
    int m_suggestedPort = 0;
    double m_now = 0;
    QJsonArray m_items;
    QList<agents::HostChoice> m_hosts;
    // Дерево `GET /hosts` для окна привязки.
    QJsonArray m_hostTree;

    QTabWidget *m_tabs = nullptr;
    AgentTasksWidget *m_tasks = nullptr;
    QLabel *m_error = nullptr;
    QTableWidget *m_table = nullptr;
    QCheckBox *m_showAll = nullptr;
    QLineEdit *m_search = nullptr;
    QPushButton *m_approveButton = nullptr;
    QPushButton *m_rejectButton = nullptr;
    QPushButton *m_forgetButton = nullptr;
    QPushButton *m_uninstallButton = nullptr;
    QLabel *m_serverStatus = nullptr;
    QPushButton *m_toggle = nullptr;
    QLabel *m_conflict = nullptr;
    QPushButton *m_usePort = nullptr;
    QCheckBox *m_enabled = nullptr;
    QSpinBox *m_port = nullptr;
    QSpinBox *m_interval = nullptr;
    QLineEdit *m_address = nullptr;
    QLabel *m_fingerprint = nullptr;
    QLineEdit *m_enrollKey = nullptr;
    QPushButton *m_copyKey = nullptr;
    QPushButton *m_newKey = nullptr;
    QPushButton *m_saveScript = nullptr;
    QToolButton *m_manualHelp = nullptr;
    QPushButton *m_save = nullptr;
    QPushButton *m_close = nullptr;
};

} // namespace dno
