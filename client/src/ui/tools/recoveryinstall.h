#pragma once

#include <QDialog>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QStringList>

class QLabel;
class QPlainTextEdit;
class QPushButton;

namespace dno {

class CoreConnection;
class DeviceTreeView;

// Страница «Рекавери» окна дисков. Цель содержит PARTUUID и признак исправления только загрузки.
class RecoveryInstallDialog : public QDialog
{
    Q_OBJECT

public:
    RecoveryInstallDialog(CoreConnection *connection, const QJsonArray &tree, QWidget *parent);
    void handleEvent(const QString &type, const QJsonObject &data);
    QLabel *status() const { return m_status; }
    bool isRunning() const { return !m_pending.isEmpty() || !m_active.isEmpty(); }
    QString runId(const QString &iid) const { return m_active.key(iid); }

signals:
    void runningChanged();

protected:
    void closeEvent(QCloseEvent *event) override;

private:
    enum Column { Host, Esp, Space, State };
    QStringList selected(bool eligibleOnly) const;
    void updateButtons();
    void start(bool install);
    void dispatch();
    void finish(const QString &run, const QJsonObject &result);
    void setCell(const QString &iid, Column column, const QString &text);
    void connectionLost();

    CoreConnection *m_connection;
    DeviceTreeView *m_tree;
    QLabel *m_status;
    QPushButton *m_check;
    QPushButton *m_install;
    QPlainTextEdit *m_log;
    QHash<QString, QJsonObject> m_targets;
    QHash<QString, QString> m_active;
    QStringList m_pending;
    bool m_installing = false;
    int m_total = 0;
    int m_errors = 0;
};

} // namespace dno
