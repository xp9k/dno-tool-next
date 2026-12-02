#include "core/discovery.h"

#include "core/sessionuser.h"
#include "protocol/paths.h"

#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>

namespace dno {

std::optional<Discovery> readDiscovery(const QString &base)
{
    // Каталог данных ядра (системное хранилище) принадлежит root: читается с правами root.
    sessionuser::RootFsScope rootScope;
    QFile file(paths::discoveryFile(base));
    if (!file.open(QIODevice::ReadOnly))
        return std::nullopt;
    QJsonParseError error{};
    const QJsonDocument doc = QJsonDocument::fromJson(file.readAll(), &error);
    if (error.error != QJsonParseError::NoError || !doc.isObject())
        return std::nullopt;
    const QJsonObject obj = doc.object();
    Discovery d;
    d.instanceId = obj.value(QStringLiteral("instance_id")).toString();
    d.pid = static_cast<qint64>(obj.value(QStringLiteral("pid")).toDouble());
    d.host = obj.value(QStringLiteral("host")).toString();
    d.port = obj.value(QStringLiteral("port")).toInt();
    d.apiVersion = obj.value(QStringLiteral("api_version")).toInt();
    d.version = obj.value(QStringLiteral("version")).toString();
    d.startedAt = obj.value(QStringLiteral("started_at")).toDouble();
    if (d.instanceId.isEmpty() || d.host.isEmpty() || d.port <= 0 || d.port > 65535)
        return std::nullopt;
    return d;
}

std::optional<QString> readToken(const QString &base)
{
    sessionuser::RootFsScope rootScope;
    QFile file(paths::tokenFile(base));
    if (!file.open(QIODevice::ReadOnly))
        return std::nullopt;
    const QString token = QString::fromUtf8(file.readAll()).trimmed();
    if (token.isEmpty())
        return std::nullopt;
    return token;
}

} // namespace dno
