#pragma once

#include <QHash>
#include <QObject>
#include <QPointer>

class QProcess;

namespace dno {

class CoreConnection;

// Локальные команды задач, которые передаёт ядро-служба (событие local.run для этого
// клиента): процесс запускается от имени пользователя клиента, вывод уходит в ядро частями.
class LocalRunner : public QObject
{
    Q_OBJECT

public:
    explicit LocalRunner(CoreConnection *connection, QObject *parent = nullptr);

    int running() const { return m_processes.size(); }

private:
    void start(const QString &runId, const QString &command);
    void cancel(const QString &runId);
    void sendOutput(const QString &runId, const QByteArray &data);

    CoreConnection *m_connection;
    QHash<QString, QPointer<QProcess>> m_processes;
};

} // namespace dno
