#include "ui/main/localrunner.h"
#include "core/sessionuser.h"

#include "core/coreconnection.h"

#include <QJsonObject>
#include <QProcess>
#include <QStringDecoder>

namespace dno {

LocalRunner::LocalRunner(CoreConnection *connection, QObject *parent) : QObject(parent), m_connection(connection)
{
    connect(connection, &CoreConnection::eventReceived, this, [this](const QJsonObject &event) {
        const QString type = event.value(QStringLiteral("type")).toString();
        if (type != QLatin1String("local.run") && type != QLatin1String("local.cancel"))
            return;
        const QJsonObject data = event.value(QStringLiteral("data")).toObject();
        if (data.value(QStringLiteral("client_id")).toString() != m_connection->clientId())
            return;
        const QString runId = data.value(QStringLiteral("run_id")).toString();
        if (type == QLatin1String("local.run"))
            start(runId, data.value(QStringLiteral("command")).toString());
        else
            cancel(runId);
    });
}

void LocalRunner::start(const QString &runId, const QString &command)
{
    auto *process = new QProcess(this);
    process->setProcessChannelMode(QProcess::MergedChannels);
#ifdef Q_OS_WIN
    // Строка команды передаётся cmd как есть (как shell=True в ядре).
    process->setProgram(QStringLiteral("cmd.exe"));
    process->setNativeArguments(QStringLiteral("/d /s /c \"%1\"").arg(command));
#else
    process->setProgram(QStringLiteral("/bin/sh"));
    process->setArguments({QStringLiteral("-c"), command});
#endif
    process->setStandardInputFile(QProcess::nullDevice());
    // Локальные команды заданий идут от пользователя сеанса, их файлы принадлежат ему.
    sessionuser::runAsUser(*process);
    m_processes.insert(runId, process);
    connect(process, &QProcess::readyRead, this, [this, runId, process] { sendOutput(runId, process->readAll()); });
    connect(process, &QProcess::finished, this, [this, runId, process](int code, QProcess::ExitStatus status) {
        sendOutput(runId, process->readAll());
        m_processes.remove(runId);
        m_connection->request(QByteArrayLiteral("POST"), QStringLiteral("/local-runs/%1/finish").arg(runId),
                              QJsonObject{{QStringLiteral("success"), status == QProcess::NormalExit && code == 0}}, {},
                              this, [](const ApiResult &) {});
        process->deleteLater();
    });
    connect(process, &QProcess::errorOccurred, this, [this, runId, process](QProcess::ProcessError error) {
        if (error != QProcess::FailedToStart)
            return;
        m_processes.remove(runId);
        m_connection->request(QByteArrayLiteral("POST"), QStringLiteral("/local-runs/%1/finish").arg(runId),
                              QJsonObject{{QStringLiteral("success"), false},
                                          {QStringLiteral("error"), QStringLiteral("Ошибка выполнения локальной команды: %1")
                                                                        .arg(process->errorString())}},
                              {}, this, [](const ApiResult &) {});
        process->deleteLater();
    });
    process->start();
}

void LocalRunner::cancel(const QString &runId)
{
    if (QProcess *process = m_processes.value(runId))
        process->kill();
}

void LocalRunner::sendOutput(const QString &runId, const QByteArray &data)
{
    if (data.isEmpty())
        return;
    // Вывод консоли: UTF-8, иначе локальная кодировка системы.
    QStringDecoder utf8(QStringDecoder::Utf8, QStringDecoder::Flag::Stateless);
    QString text = utf8.decode(data);
    if (utf8.hasError())
        text = QString::fromLocal8Bit(data);
    m_connection->request(QByteArrayLiteral("POST"), QStringLiteral("/local-runs/%1/output").arg(runId),
                          QJsonObject{{QStringLiteral("text"), text}}, {}, this, [](const ApiResult &) {});
}

} // namespace dno
