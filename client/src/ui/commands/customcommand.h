#pragma once

#include <QByteArray>
#include <QDialog>
#include <QJsonObject>
#include <QList>
#include <QStringList>

#include <optional>
#include <utility>

class QCheckBox;
class QComboBox;
class QLabel;
class QMenuBar;
class QPushButton;
class QSpinBox;
class QSplitter;
class QTableWidget;
class QToolButton;

namespace dno {

class ScriptEditor;
class ShellCodeEditor;

// Своя команда: разовый SSH-скрипт без записи в commands.json.
struct CustomCommand {
    static constexpr int MinTimeoutSec = 1;
    static constexpr int MaxTimeoutSec = 7 * 24 * 3600;

    QString script;
    bool desktopSession = false;
    bool background = false;
    int timeout = 300;
    QList<std::pair<QString, QString>> env;

    // Причины, по которым запуск невозможен; пусто - можно.
    QStringList errors() const;
    // Текст шага: экспорт переменных, затем скрипт.
    QString scriptText() const;
    // Задача в формате commands.json.
    QJsonObject buildTask() const;
};

QString envNameError(const QString &name);
// «90 с» -> «1 мин 30 с».
QString formatDuration(int seconds);

// Хост для окна: имя, адрес.
struct CommandHost {
    QString name;
    QString host;
};

// Последний ввод (только в памяти, в скрипте могут быть пароли) и геометрия окна
// (ViewState custom_command).
struct CustomCommandStore {
    std::optional<CustomCommand> draft;
    QByteArray geometry() const;
    void saveGeometry(const QByteArray &value) const;
};

// Окно «Своя команда».
class CustomCommandDialog : public QDialog
{
    Q_OBJECT

public:
    CustomCommandDialog(const QList<CommandHost> &hosts, CustomCommandStore *store, int defaultTimeout,
                        QWidget *parent = nullptr);

    CustomCommand command() const;
    ShellCodeEditor *editor() const;
    QLabel *hostsLabel() const { return m_hostsLabel; }
    QLabel *messageLabel() const { return m_messageLabel; }
    QPushButton *runButton() const { return m_runButton; }
    QComboBox *environmentCombo() const { return m_environment; }
    QSpinBox *timeoutSpin() const { return m_timeout; }
    QCheckBox *backgroundCheck() const { return m_background; }
    QTableWidget *envTable() const { return m_envTable; }
    QPushButton *envAddButton() const { return m_envAdd; }
    QMenuBar *menuBar() const { return m_menuBar; }

    void done(int result) override;
    void openScriptFile(const QString &path);

private:
    void buildMenus();
    QWidget *buildOptions();
    void apply(const std::optional<CustomCommand> &command);
    void updateState();
    void updateHostsLabel();
    int appendEnvRow(const QString &name = {}, const QString &value = {});
    void addEnvRow();
    void removeEnvRows();
    void updateEnvButtons();
    void openScript();
    void insertParam(const QString &param);
    void onRun();

    QList<CommandHost> m_hosts;
    CustomCommandStore *m_store;
    int m_defaultTimeout;
    QMenuBar *m_menuBar = nullptr;
    QLabel *m_hostsLabel = nullptr;
    QSplitter *m_splitter = nullptr;
    ScriptEditor *m_scriptEditor = nullptr;
    QLabel *m_messageLabel = nullptr;
    QPushButton *m_cancelButton = nullptr;
    QPushButton *m_runButton = nullptr;
    QComboBox *m_environment = nullptr;
    QSpinBox *m_timeout = nullptr;
    QToolButton *m_timeoutPresets = nullptr;
    QLabel *m_timeoutHint = nullptr;
    QCheckBox *m_background = nullptr;
    QTableWidget *m_envTable = nullptr;
    QPushButton *m_envAdd = nullptr;
    QPushButton *m_envRemove = nullptr;
};

} // namespace dno
