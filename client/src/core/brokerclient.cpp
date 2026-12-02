#include "core/brokerclient.h"
#include "core/sessionuser.h"

#include <QElapsedTimer>
#include <QJsonDocument>
#include <QJsonObject>
#include <QThread>
#include <QtGlobal>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <QLocalSocket>
#endif

namespace dno {

namespace {

constexpr int ProtocolVersion = 1;

QByteArray requestLine(const QString &operation)
{
    QJsonObject request;
    request.insert(QStringLiteral("v"), ProtocolVersion);
    request.insert(QStringLiteral("op"), operation);
    // Программа администратора (root через pkexec или sudo) называет пользователя сеанса: служба открывает его
    // данные и выдаёт токен администратора. Обычному клиенту служба доверяет только данным ОС и поле игнорирует.
    if (const unsigned uid = sessionuser::clientUid(); uid != 0)
        request.insert(QStringLiteral("uid"), static_cast<qint64>(uid));
    return QJsonDocument(request).toJson(QJsonDocument::Compact) + '\n';
}

#ifdef Q_OS_WIN

QByteArray exchange(const QString &name, const QByteArray &request, int timeoutMs)
{
    const std::wstring path = name.toStdWString();
    QElapsedTimer clock;
    clock.start();
    HANDLE pipe = INVALID_HANDLE_VALUE;
    // Служба держит канал свободным, но экземпляры могут быть заняты другими клиентами: ждём слот.
    while (true) {
        // SECURITY_IMPERSONATION: служба должна получить токен клиента, чтобы открыть его файлы.
        pipe = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                           SECURITY_SQOS_PRESENT | SECURITY_IMPERSONATION, nullptr);
        if (pipe != INVALID_HANDLE_VALUE)
            break;
        const DWORD code = GetLastError();
        if (code != ERROR_PIPE_BUSY || clock.elapsed() >= timeoutMs)
            return {};
        WaitNamedPipeW(path.c_str(), 100);
    }
    DWORD written = 0;
    QByteArray response;
    if (WriteFile(pipe, request.constData(), static_cast<DWORD>(request.size()), &written, nullptr)) {
        // Без OVERLAPPED чтение блокирует поток: ждём данные опросом, с пределом по времени.
        while (clock.elapsed() < timeoutMs && !response.endsWith('\n')) {
            DWORD available = 0;
            if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr))
                break;  // служба закрыла канал
            if (available == 0) {
                QThread::msleep(10);
                continue;
            }
            char buffer[4096];
            DWORD read = 0;
            if (!ReadFile(pipe, buffer, sizeof(buffer), &read, nullptr) || read == 0)
                break;
            response.append(buffer, static_cast<qsizetype>(read));
        }
    }
    CloseHandle(pipe);
    return response;
}

#else

QByteArray exchange(const QString &name, const QByteArray &request, int timeoutMs)
{
    QLocalSocket socket;
    socket.connectToServer(name);
    if (!socket.waitForConnected(timeoutMs))
        return {};
    socket.write(request);
    if (!socket.waitForBytesWritten(timeoutMs))
        return {};
    QByteArray response;
    QElapsedTimer clock;
    clock.start();
    while (!response.endsWith('\n') && clock.elapsed() < timeoutMs) {
        if (!socket.waitForReadyRead(qMax(1, timeoutMs - static_cast<int>(clock.elapsed()))))
            break;
        response += socket.readAll();
    }
    return response;
}

#endif

} // namespace

QString brokerEndpoint()
{
    const QString custom = qEnvironmentVariable("DNO_BROKER_ENDPOINT").trimmed();
    if (!custom.isEmpty())
        return custom;
#ifdef Q_OS_WIN
    return QStringLiteral("\\\\.\\pipe\\dno-core-broker");
#else
    return QStringLiteral("/run/dno-tool/broker.sock");
#endif
}

BrokerReply parseBrokerReply(const QByteArray &line)
{
    BrokerReply reply;
    QJsonParseError parseError{};
    const QJsonDocument doc = QJsonDocument::fromJson(line.trimmed(), &parseError);
    if (parseError.error != QJsonParseError::NoError || !doc.isObject())
        return reply;
    const QJsonObject root = doc.object();
    if (root.value(QStringLiteral("v")).toInt() != ProtocolVersion)
        return reply;
    reply.reachable = true;
    reply.ok = root.value(QStringLiteral("ok")).toBool();
    if (!reply.ok) {
        const QJsonObject error = root.value(QStringLiteral("error")).toObject();
        reply.errorCode = error.value(QStringLiteral("code")).toString();
        reply.errorMessage = error.value(QStringLiteral("message")).toString();
        return reply;
    }
    reply.state = root.value(QStringLiteral("state")).toString();
    reply.retryMs = root.value(QStringLiteral("retry_ms")).toInt(reply.retryMs);
    const QJsonObject endpoint = root.value(QStringLiteral("endpoint")).toObject();
    reply.host = endpoint.value(QStringLiteral("host")).toString();
    reply.port = endpoint.value(QStringLiteral("port")).toInt();
    reply.token = root.value(QStringLiteral("token")).toString();
    reply.instanceId = root.value(QStringLiteral("instance_id")).toString();
    const QJsonObject runtime = root.value(QStringLiteral("runtime")).toObject();
    reply.user = runtime.value(QStringLiteral("user")).toString();
    reply.machineRights = runtime.value(QStringLiteral("machine_rights")).toBool(false);
    return reply;
}

BrokerReply requestBroker(const QString &operation, int timeoutMs)
{
    const QByteArray response = exchange(brokerEndpoint(), requestLine(operation), timeoutMs);
    if (response.isEmpty())
        return {};
    return parseBrokerReply(response);
}

} // namespace dno
