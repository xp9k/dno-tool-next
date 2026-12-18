#pragma once

#include <QDialog>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QStringList>

class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QPushButton;

namespace dno {

class CoreConnection;
class DeviceTreeView;

// Страница «Рекавери» окна дисков. Цель содержит PARTUUID и признак исправления только загрузки.
// Здесь же пароль консоли Recovery, загруженного на хосте вручную (recovery.console_password, ядро хранит
// хэш): изменённый пароль сохраняется перед проверкой или установкой, затем хосты проверяются заново.
class RecoveryInstallDialog : public QDialog
{
    Q_OBJECT

public:
    RecoveryInstallDialog(CoreConnection *connection, const QJsonArray &tree, QWidget *parent);
    void handleEvent(const QString &type, const QJsonObject &data);
    QLabel *status() const { return m_status; }
    bool isRunning() const { return !m_pending.isEmpty() || !m_active.isEmpty(); }
    QString runId(const QString &iid) const { return m_active.key(iid); }
    QLineEdit *passwordEdit() const { return m_password; }
    QLineEdit *repeatEdit() const { return m_repeat; }
    // Пароль введён и ещё не сохранён в ядре.
    bool passwordModified() const;

signals:
    void runningChanged();

protected:
    void closeEvent(QCloseEvent *event) override;

private:
    enum Column { Host, Esp, Space, State };
    QStringList selected(bool eligibleOnly) const;
    void updateButtons();
    void start(bool install);
    void run(bool install);
    void loadPassword();
    void dispatch();
    void finish(const QString &run, const QJsonObject &result);
    void setCell(const QString &iid, Column column, const QString &text);
    // Состояние хоста в DNO Recovery (событие partitions.agent) в колонке «Состояние».
    void showAgent(const QJsonObject &agent);
    void connectionLost();

    CoreConnection *m_connection;
    DeviceTreeView *m_tree;
    QLabel *m_status;
    QPushButton *m_check;
    QPushButton *m_install;
    QPlainTextEdit *m_log;
    QLineEdit *m_password = nullptr;
    QLineEdit *m_repeat = nullptr;
    bool m_savingPassword = false;
    QHash<QString, QJsonObject> m_targets;
    QHash<QString, QString> m_active;
    QStringList m_pending;
    bool m_installing = false;
    int m_total = 0;
    int m_errors = 0;
};

} // namespace dno
