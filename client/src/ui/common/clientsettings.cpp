#include "ui/common/clientsettings.h"

#include "protocol/configfile.h"
#include "ui/common/viewstate.h"

#include <QJsonArray>
#include <QSet>
#include <QVariantList>

namespace dno {

namespace {

QString path(const QString &key)
{
    return QStringLiteral("settings/") + key;
}

} // namespace

ClientSettings::ClientSettings() : m_settings(ViewState::fileName(), configfile::settingsFormat()) {}

QVariant ClientSettings::value(const QString &key, const QVariant &fallback) const
{
    m_settings.sync();  // другой экземпляр или процесс мог записать значение
    return m_settings.value(path(key), fallback);
}

QString ClientSettings::string(const QString &key, const QString &fallback) const
{
    const QVariant stored = value(key);
    return stored.isValid() && stored.typeId() == QMetaType::QString ? stored.toString() : fallback;
}

bool ClientSettings::boolean(const QString &key, bool fallback) const
{
    const QVariant stored = value(key);
    return stored.isValid() && stored.typeId() == QMetaType::Bool ? stored.toBool() : fallback;
}

int ClientSettings::integer(const QString &key, int fallback) const
{
    const QVariant stored = value(key);
    bool ok = false;
    const int number = stored.typeId() == QMetaType::Bool ? 0 : stored.toInt(&ok);
    return ok ? number : fallback;
}

double ClientSettings::number(const QString &key, double fallback) const
{
    const QVariant stored = value(key);
    bool ok = false;
    const double number = stored.typeId() == QMetaType::Bool ? 0 : stored.toDouble(&ok);
    return ok ? number : fallback;
}

QStringList ClientSettings::stringList(const QString &key, const QStringList &fallback) const
{
    const QVariant stored = value(key);
    if (stored.typeId() != QMetaType::QVariantList && stored.typeId() != QMetaType::QStringList)
        return fallback;
    QStringList result;
    for (const QVariant &item : stored.toList()) {
        if (item.typeId() != QMetaType::QString)
            return fallback;
        result.append(item.toString());
    }
    return result;
}

bool ClientSettings::contains(const QString &key) const
{
    m_settings.sync();
    return m_settings.contains(path(key));
}

void ClientSettings::setValue(const QString &key, const QVariant &value)
{
    m_settings.setValue(path(key), value);
    m_settings.sync();
}

void ClientSettings::clear()
{
    m_settings.remove(QStringLiteral("settings"));
    m_settings.sync();
}

void ClientSettings::setValues(const QVariantMap &values)
{
    for (auto it = values.cbegin(); it != values.cend(); ++it)
        m_settings.setValue(path(it.key()), it.value());
    m_settings.sync();
}

QJsonObject cameraViewSettings()
{
    const ClientSettings client;
    return QJsonObject{
        {QStringLiteral("player"), client.string(QStringLiteral("camera_player"), QStringLiteral("vlc"))},
        {QStringLiteral("player_args"), client.string(QStringLiteral("camera_player_args"))},
        {QStringLiteral("preview_transport"), client.string(QStringLiteral("camera_preview_transport"), QStringLiteral("tcp"))},
        {QStringLiteral("preview_decoding"), client.string(QStringLiteral("camera_preview_decoding"), QStringLiteral("gpu"))},
        {QStringLiteral("preview_output"), client.string(QStringLiteral("camera_preview_output"), QStringLiteral("gpu"))},
        {QStringLiteral("preview_fps"), client.integer(QStringLiteral("camera_preview_fps"), 25)},
        {QStringLiteral("preview_resolution"),
         client.string(QStringLiteral("camera_preview_resolution"), QStringLiteral("1920x1080"))},
    };
}

QJsonObject topologySettings()
{
    const ClientSettings client;
    QJsonObject out;
    const auto range = [&](const char *name, int fallback, int low, int high) {
        const QString key = QStringLiteral("topology_") + QLatin1String(name);
        const int value = client.integer(key, fallback);
        out.insert(key, value >= low && value <= high ? value : fallback);
    };
    range("max_hops", 20, 1, 40);
    range("trace_timeout", 5000, 200, 10000);
    range("trace_retries", 1, 0, 3);
    range("spread", 100, 40, 150);
    for (const char *name : {"scan_found_subnets", "exact_routes", "merge_unknown"}) {
        const QString key = QStringLiteral("topology_") + QLatin1String(name);
        out.insert(key, client.boolean(key, false));
    }
    const auto choice = [&](const char *name, const QStringList &allowed) {
        const QString key = QStringLiteral("topology_") + QLatin1String(name);
        const QString value = client.string(key, allowed.first());
        out.insert(key, allowed.contains(value) ? value : allowed.first());
    };
    choice("discovery_mode", {QStringLiteral("icmp"), QStringLiteral("icmp_tcp")});
    choice("layout", {QStringLiteral("circles"), QStringLiteral("rings")});
    choice("edge_style", {QStringLiteral("ants"), QStringLiteral("plain")});
    choice("node_style", {QStringLiteral("scheme"), QStringLiteral("icons")});
    out.insert(QStringLiteral("topology_subnets"), client.string(QStringLiteral("topology_subnets")));
    // TCP-порты: от 1 до 8 уникальных 1..65535.
    QJsonArray ports;
    QSet<int> seen;
    bool valid = true;
    for (const QVariant &item : client.value(QStringLiteral("topology_tcp_ports")).toList()) {
        bool ok = false;
        const int port = item.typeId() == QMetaType::Bool ? 0 : item.toInt(&ok);
        if (!ok || port < 1 || port > 65535 || seen.contains(port)) {
            valid = false;
            break;
        }
        seen.insert(port);
        ports.append(port);
    }
    if (!valid || ports.isEmpty() || ports.size() > 8)
        ports = QJsonArray{22, 80, 443};
    out.insert(QStringLiteral("topology_tcp_ports"), ports);
    return out;
}

void saveTopologySettings(const QJsonObject &values)
{
    ClientSettings client;
    for (auto it = values.begin(); it != values.end(); ++it)
        client.setValue(it.key(), it.value().toVariant());
}

void saveCameraViewSettings(const QJsonObject &values)
{
    ClientSettings client;
    for (auto it = values.begin(); it != values.end(); ++it)
        client.setValue(QStringLiteral("camera_") + it.key(), it.value().toVariant());
}

} // namespace dno
