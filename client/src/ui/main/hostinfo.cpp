#include "ui/main/hostinfo.h"

#include "core/coreconnection.h"
#include "ui/common/recoverystate.h"
#include "ui/main/toolbars.h"

#include <QFileInfo>
#include <QJsonArray>

namespace dno {

namespace hostinfo {

QStringList defaultTooltipFields()
{
    return {QStringLiteral("name"), QStringLiteral("host"), QStringLiteral("port"), QStringLiteral("node"),
            QStringLiteral("user"), QStringLiteral("login_time"), QStringLiteral("uptime"), QStringLiteral("vnc")};
}

bool isCollectedCaptionField(const QString &key)
{
    return key == QLatin1String("hostname") || key == QLatin1String("user");
}

// Общее для полей из сведений: хост не в сети - пусто, данных ещё нет - многоточие
// на время запроса; nullopt - снимок есть.
static std::optional<QString> collectedValue(bool online, const QJsonObject &info, bool fetching)
{
    if (!online)
        return QString();
    if (info.isEmpty())
        return fetching ? QString::fromUtf8(PendingText) : QString();
    return std::nullopt;
}

QString userCaption(bool online, const QJsonObject &info, bool fetching, const QString &mode)
{
    if (const auto early = collectedValue(online, info, fetching))
        return *early;
    const QString user = info.value(QStringLiteral("user")).toString().trimmed();
    if (user.isEmpty())
        return QString::fromUtf8(NoUserText);
    const QString full = info.value(QStringLiteral("user_full")).toString().trimmed();
    if (full.isEmpty() || full == user || mode == QLatin1String("login"))
        return user;
    if (mode == QLatin1String("full"))
        return full;
    return QStringLiteral("%1 (%2)").arg(user, full);
}

QString hostnameCaption(bool online, const QJsonObject &info, bool fetching)
{
    if (const auto early = collectedValue(online, info, fetching))
        return *early;
    return info.value(QStringLiteral("hostname")).toString().trimmed();
}

QString captionText(const QJsonObject &host, const QStringList &fields, bool online, const QJsonObject &info,
                    bool fetching, const QString &mode)
{
    QStringList parts;
    QSet<QString> seen;
    for (const QString &key : fields) {
        if (seen.contains(key))
            continue;
        seen.insert(key);
        QString value;
        if (key == QLatin1String("name"))
            value = host.value(QStringLiteral("name")).toString();
        else if (key == QLatin1String("host"))
            value = host.value(QStringLiteral("host")).toString();
        else if (key == QLatin1String("hostname"))
            value = hostnameCaption(online, info, fetching);
        else if (key == QLatin1String("user"))
            value = userCaption(online, info, fetching, mode);
        else
            continue;
        value = value.trimmed();
        if (!value.isEmpty())
            parts.append(value);
    }
    return parts.join(QStringLiteral(" - "));
}

Recording remoteRecording(bool online, const QJsonObject &info)
{
    // Ядро пишет «идёт запись», «идёт трансляция» или «идут запись и трансляция».
    const QString text = info.value(QStringLiteral("recording")).toString().trimmed();
    if (!online || text.isEmpty())
        return Recording::None;
    return text.contains(QStringLiteral("запись")) ? Recording::Record : Recording::Stream;
}

QString tooltipText(const QJsonObject &host, const QStringList &enabled, int sshPort, bool showLive, bool online,
                    const QJsonObject &info, bool fetching, const QJsonObject &local)
{
    QStringList lines;
    QStringList live;
    const int port = host.value(QStringLiteral("port")).toInt();
    for (const TooltipField &field : tooltipMenuFields()) {
        if (!enabled.contains(field.key) || field.live)
            continue;
        QString value;
        if (field.key == QLatin1String("name"))
            value = host.value(QStringLiteral("name")).toString();
        else if (field.key == QLatin1String("host"))
            value = host.value(QStringLiteral("host")).toString();
        else if (field.key == QLatin1String("port"))
            value = QString::number(port > 0 ? port : sshPort);
        // «Нода» - только у хостов удалённых нод: имя секции ноды в дереве.
        else if (field.key == QLatin1String("node"))
            value = host.value(QStringLiteral("node_name")).toString();
        if (!value.isEmpty())
            lines << QStringLiteral("%1: %2").arg(field.label, value);
    }
    if (showLive && online) {
        bool anyLive = false;
        for (const TooltipField &field : tooltipMenuFields()) {
            if (!enabled.contains(field.key) || !field.live)
                continue;
            anyLive = true;
            const QString value = info.value(field.key).toString();
            if (!value.isEmpty())
                live << QStringLiteral("%1: %2").arg(field.label, value);
        }
        if (info.isEmpty() && anyLive && fetching)
            live << QStringLiteral("Данные запрашиваются…");
    }
    // Запись или трансляция на хосте видна всегда, когда сведения собираются: это
    // предупреждение, а не поле на выбор.
    const QString recording = info.value(QStringLiteral("recording")).toString().trimmed();
    if (online && !recording.isEmpty())
        live.prepend(QStringLiteral("Удалённая запись: %1").arg(recording));
    if (local.value(QStringLiteral("active")).toBool()) {
        const QString path = local.value(QStringLiteral("path")).toString();
        live.append(QStringLiteral("Запись трансляции на этот компьютер%1")
                        .arg(path.isEmpty() ? QString() : QStringLiteral(": ") + QFileInfo(path).fileName()));
    }
    return (lines + live).join(QLatin1Char('\n'));
}

} // namespace hostinfo

HostInfoStore::HostInfoStore(CoreConnection *connection, QObject *parent) : QObject(parent), m_connection(connection) {}

void HostInfoStore::setLocalRecordings(const QJsonArray &items)
{
    // Список перерисовывает только хосты, у которых запись началась, кончилась или сменила файл:
    // событие во время записи приходит раз в секунду.
    QHash<QString, QJsonObject> next;
    for (const QJsonValue &value : items) {
        const QJsonObject item = value.toObject();
        if (item.value(QStringLiteral("active")).toBool())
            next.insert(item.value(QStringLiteral("iid")).toString(), item);
    }
    QSet<QString> changed;
    const auto same = [](const QJsonObject &a, const QJsonObject &b) {
        return a.value(QStringLiteral("path")) == b.value(QStringLiteral("path"));
    };
    for (auto it = m_local.cbegin(); it != m_local.cend(); ++it)
        if (!next.contains(it.key()) || !same(it.value(), next.value(it.key())))
            changed.insert(it.key());
    for (auto it = next.cbegin(); it != next.cend(); ++it)
        if (!m_local.contains(it.key()))
            changed.insert(it.key());
    m_local = next;
    for (const QString &iid : std::as_const(changed))
        emit updated(iid);
}

void HostInfoStore::setRecoveryAgents(const QJsonArray &items)
{
    QSet<QString> seen;
    for (const QJsonValue &value : items) {
        applyRecoveryAgent(value.toObject());
        seen.insert(value.toObject().value(QStringLiteral("iid")).toString());
    }
    for (const QString &iid : m_agents.keys()) {
        if (!seen.contains(iid)) {
            m_agents.remove(iid);
            emit updated(iid);
        }
    }
}

void HostInfoStore::applyRecoveryAgent(const QJsonObject &data)
{
    const QString iid = data.value(QStringLiteral("iid")).toString();
    if (iid.isEmpty())
        return;
    const QString state = data.value(QStringLiteral("state")).toString();
    if (state == QLatin1String("off") || state == QLatin1String("failed")) {
        if (m_agents.remove(iid))
            emit updated(iid);
        return;
    }
    if (m_agents.value(iid) == data)
        return;
    m_agents.insert(iid, data);
    emit updated(iid);
}

void HostInfoStore::setRecoveryJobs(const QJsonArray &items)
{
    QHash<QString, QJsonObject> next;
    // Записи от новых к старым: у хоста остаётся первая.
    for (const QJsonValue &value : items) {
        const QJsonObject job = value.toObject();
        const QString iid = job.value(QStringLiteral("iid")).toString();
        if (!iid.isEmpty() && !next.contains(iid))
            next.insert(iid, job);
    }
    QSet<QString> changed;
    for (auto it = m_jobs.cbegin(); it != m_jobs.cend(); ++it)
        if (next.value(it.key()) != it.value())
            changed.insert(it.key());
    for (auto it = next.cbegin(); it != next.cend(); ++it)
        if (!m_jobs.contains(it.key()))
            changed.insert(it.key());
    m_jobs = next;
    for (const QString &iid : std::as_const(changed))
        emit updated(iid);
}

void HostInfoStore::applyRecoveryJob(const QJsonObject &job)
{
    const QString iid = job.value(QStringLiteral("iid")).toString();
    const QString id = job.value(QStringLiteral("id")).toString();
    if (iid.isEmpty() || id.isEmpty())
        return;
    const QJsonObject current = m_jobs.value(iid);
    const bool same = current.value(QStringLiteral("id")).toString() == id;
    const bool active = recoverystate::jobActive(job.value(QStringLiteral("state")).toString());
    if (job.value(QStringLiteral("acknowledged")).toBool() && !active) {
        if (same) {
            m_jobs.remove(iid);
            emit updated(iid);
        }
        return;
    }
    // Событие о старом задании не заменяет более новое.
    if (!current.isEmpty() && !same
        && job.value(QStringLiteral("created")).toDouble() < current.value(QStringLiteral("created")).toDouble())
        return;
    if (current == job)
        return;
    m_jobs.insert(iid, job);
    emit updated(iid);
}

void HostInfoStore::reload()
{
    m_connection->get(QStringLiteral("/partitions/agents"), this, [this](const ApiResult &result) {
        if (result.ok)
            setRecoveryAgents(result.object().value(QStringLiteral("items")).toArray());
    });
    m_connection->request("GET", QStringLiteral("/partitions/jobs"), QJsonValue(), {{QStringLiteral("active"), QStringLiteral("1")}},
                          this, [this](const ApiResult &result) {
                              if (result.ok)
                                  setRecoveryJobs(result.object().value(QStringLiteral("items")).toArray());
                          });
    m_connection->get(QStringLiteral("/recording/local"), this, [this](const ApiResult &result) {
        if (result.ok)
            setLocalRecordings(result.object().value(QStringLiteral("items")).toArray());
    });
    m_connection->get(QStringLiteral("/hosts-info"), this, [this](const ApiResult &result) {
        if (!result.ok)
            return;
        m_info.clear();
        m_fetching.clear();
        const QJsonObject items = result.object().value(QStringLiteral("items")).toObject();
        for (auto it = items.begin(); it != items.end(); ++it)
            m_info.insert(it.key(), it.value().toObject());
        for (const QJsonValue &value : result.object().value(QStringLiteral("fetching")).toArray())
            m_fetching.insert(value.toString());
        emit updated(QString());
    });
}

void HostInfoStore::handleEvent(const QJsonObject &data)
{
    const QString iid = data.value(QStringLiteral("iid")).toString();
    if (iid.isEmpty())
        return;
    if (data.value(QStringLiteral("fetching")).toBool())
        m_fetching.insert(iid);
    else
        m_fetching.remove(iid);
    const QJsonValue info = data.value(QStringLiteral("info"));
    if (info.isObject())
        m_info.insert(iid, info.toObject());
    else if (!data.value(QStringLiteral("fetching")).toBool())
        m_info.remove(iid);
    emit updated(iid);
}

void HostInfoStore::request(const QString &iid, bool force)
{
    m_connection->request("POST", QStringLiteral("/hosts/%1/info/request").arg(iid),
                          QJsonObject{{QStringLiteral("force"), force}}, {}, this, [this, iid](const ApiResult &result) {
                              const QJsonValue info = result.object().value(QStringLiteral("info"));
                              if (result.ok && info.isObject() && !m_info.contains(iid)) {
                                  m_info.insert(iid, info.toObject());
                                  emit updated(iid);
                              }
                          });
}

} // namespace dno
