#include "core/tooldata.h"

#include "core/apiresult.h"
#include "core/coreconnection.h"
#include "protocol/protocol.h"

#include <QJsonArray>
#include <QUrl>

namespace dno {

namespace {

QString encoded(const QString &segment)
{
    return QString::fromLatin1(QUrl::toPercentEncoding(segment));
}

QStringList strings(const QJsonValue &value)
{
    QStringList out;
    for (const QJsonValue &item : value.toArray())
        out << item.toString();
    return out;
}

} // namespace

ToolData::ToolData(CoreConnection *connection, QString name, QObject *parent)
    : QObject(parent), m_connection(connection), m_name(std::move(name))
{
    connect(connection, &CoreConnection::resyncRequired, this, [this] {
        reload();
        reloadHosts();
    });
    connect(connection, &CoreConnection::eventReceived, this, &ToolData::onEvent);
}

QString ToolData::toolPath() const
{
    return QStringLiteral("/storage/tools/") + encoded(m_name);
}

QString ToolData::hostPath(const QString &iid) const
{
    return QStringLiteral("/storage/host-data/%1/%2").arg(encoded(m_name), encoded(iid));
}

bool ToolData::check(const ApiResult &result)
{
    if (!result.ok)
        emit failed(result.message);
    return result.ok;
}

QJsonValue ToolData::value(const QString &key, const QJsonValue &fallback) const
{
    return m_values.contains(key) ? m_values.value(key) : fallback;
}

void ToolData::reload()
{
    m_connection->get(toolPath(), this, [this](const ApiResult &result) {
        if (!check(result))
            return;
        const QJsonObject items = result.object().value(QStringLiteral("items")).toObject();
        const bool changedKeys = items != m_values;
        m_values = items;
        m_loaded = true;
        emit loaded();
        if (changedKeys)
            emit changed(m_values.keys());
    });
}

void ToolData::setValue(const QString &key, const QJsonValue &value)
{
    patch(QJsonObject{{key, value}}, {});
}

void ToolData::remove(const QString &key)
{
    patch({}, {key});
}

void ToolData::patch(const QJsonObject &set, const QStringList &remove)
{
    const QJsonObject body{{QStringLiteral("set"), set}, {QStringLiteral("delete"), QJsonArray::fromStringList(remove)}};
    m_connection->request(QByteArrayLiteral("PATCH"), toolPath(), body, {}, this, [this](const ApiResult &result) {
        if (!check(result))
            return;
        // Событие storage.changed придёт само; ответ уже несёт новые значения.
        m_values = result.object().value(QStringLiteral("items")).toObject();
        m_loaded = true;
    });
}

QJsonValue ToolData::hostValue(const QString &iid, const QString &key, const QJsonValue &fallback) const
{
    const auto it = m_hosts.constFind(iid);
    if (it == m_hosts.constEnd() || !it->contains(key))
        return fallback;
    return it->value(key);
}

QHash<QString, QJsonValue> ToolData::valuesByKey(const QString &key) const
{
    QHash<QString, QJsonValue> out;
    for (auto it = m_hosts.constBegin(); it != m_hosts.constEnd(); ++it) {
        if (it->contains(key))
            out.insert(it.key(), it->value(key));
    }
    return out;
}

void ToolData::reloadHosts()
{
    m_connection->get(QStringLiteral("/storage/host-data/") + encoded(m_name), this, [this](const ApiResult &result) {
        if (!check(result))
            return;
        const QJsonObject items = result.object().value(QStringLiteral("items")).toObject();
        QHash<QString, QJsonObject> hosts;
        for (auto it = items.constBegin(); it != items.constEnd(); ++it)
            hosts.insert(it.key(), it.value().toObject());
        const QStringList iids = QStringList(hosts.keys()) + m_hosts.keys();
        m_hosts = hosts;
        emit hostDataChanged(iids, {});
    });
}

void ToolData::reloadHost(const QString &iid)
{
    m_connection->get(hostPath(iid), this, [this, iid](const ApiResult &result) {
        if (result.status == 404) {
            m_hosts.remove(iid);
        } else if (!check(result)) {
            return;
        } else {
            const QJsonObject items = result.object().value(QStringLiteral("items")).toObject();
            if (items.isEmpty())
                m_hosts.remove(iid);
            else
                m_hosts.insert(iid, items);
        }
        emit hostDataChanged({iid}, {});
    });
}

void ToolData::setHostValue(const QString &iid, const QString &key, const QJsonValue &value)
{
    patchHost(iid, QJsonObject{{key, value}}, {});
}

void ToolData::patchHost(const QString &iid, const QJsonObject &set, const QStringList &remove)
{
    const QJsonObject body{{QStringLiteral("set"), set}, {QStringLiteral("delete"), QJsonArray::fromStringList(remove)}};
    m_connection->request(QByteArrayLiteral("PATCH"), hostPath(iid), body, {}, this, [this, iid](const ApiResult &result) {
        if (!check(result))
            return;
        const QJsonObject items = result.object().value(QStringLiteral("items")).toObject();
        if (items.isEmpty())
            m_hosts.remove(iid);
        else
            m_hosts.insert(iid, items);
    });
}

void ToolData::clearHost(const QString &iid)
{
    m_connection->request(QByteArrayLiteral("DELETE"), hostPath(iid), {}, {}, this, [this, iid](const ApiResult &result) {
        if (check(result))
            m_hosts.remove(iid);
    });
}

void ToolData::clearAll()
{
    m_connection->request(QByteArrayLiteral("DELETE"), toolPath(), {}, {}, this, [this](const ApiResult &result) {
        if (!check(result))
            return;
        // Событие storage.changed {reloaded} придёт само; кэш уже пуст.
        m_values = {};
        m_hosts.clear();
        m_loaded = true;
    });
}

QJsonObject ToolData::secretValue(const QString &plain)
{
    return QJsonObject{{QStringLiteral("$secret"), plain}};
}

bool ToolData::hasSecret(const QJsonValue &value)
{
    const QJsonObject object = value.toObject();
    return object.size() == 1 && object.value(QStringLiteral("$secret")).toBool();
}

void ToolData::onEvent(const QJsonObject &event)
{
    const QString type = event.value(QStringLiteral("type")).toString();
    const QJsonObject data = event.value(QStringLiteral("data")).toObject();
    if (type == QLatin1String(protocol::event::StorageReloaded)) {
        reload();
        reloadHosts();
        return;
    }
    if (type == QLatin1String(protocol::event::HostsChanged)) {
        // Удалённые хосты (и их данные) - из кэша; после замены дерева - перечитать.
        const QString action = data.value(QStringLiteral("action")).toString();
        if (action == QLatin1String("host_deleted")) {
            const QString iid = data.value(QStringLiteral("iid")).toString();
            if (m_hosts.remove(iid))
                emit hostDataChanged({iid}, {});
        } else if (!m_hosts.isEmpty()
                   && (action == QLatin1String("folder_deleted") || action == QLatin1String("tree_replaced")
                       || action == QLatin1String("reloaded"))) {
            reloadHosts();
        }
        return;
    }
    if (type != QLatin1String(protocol::event::StorageChanged) || data.value(QStringLiteral("namespace")).toString() != m_name)
        return;
    if (data.value(QStringLiteral("reloaded")).toBool()) {
        // Данные инструмента удалены целиком: перечитать всё, таблиц больше нет.
        reload();
        reloadHosts();
        emit changed({});
        return;
    }
    const QStringList keys = strings(data.value(QStringLiteral("keys")));
    const QStringList iids = strings(data.value(QStringLiteral("iids")));
    if (iids.isEmpty()) {
        if (!keys.isEmpty())
            reload();
        if (data.value(QStringLiteral("tables")).toBool())
            emit changed({});
        return;
    }
    for (const QString &iid : iids)
        reloadHost(iid);
    if (data.value(QStringLiteral("tables")).toBool())
        emit changed({});
}

} // namespace dno
