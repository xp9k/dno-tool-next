#include "ui/common/coredata.h"

#include "core/coreconnection.h"
#include "protocol/paths.h"
#include "protocol/protocol.h"

#include "ui/common/clientsettings.h"
#include "ui/common/viewstate.h"

#include <QJsonArray>

namespace dno {

namespace {

const QStringList CaptionFields = {QStringLiteral("name"), QStringLiteral("host"), QStringLiteral("hostname"),
                                   QStringLiteral("user")};

QJsonArray toArray(const QStringList &list)
{
    QJsonArray array;
    for (const QString &item : list)
        array.append(item);
    return array;
}

QStringList fromArray(const QJsonValue &value)
{
    QStringList list;
    for (const QJsonValue &item : value.toArray())
        list.append(item.toString());
    return list;
}

// Известные поля подписи без повторов.
QStringList knownCaptions(const QStringList &list)
{
    QStringList out;
    for (const QString &item : list) {
        if (CaptionFields.contains(item) && !out.contains(item))
            out.append(item);
    }
    return out;
}

// Порядок полей: известные, недостающие в конец.
QStringList knownOrder(const QStringList &list)
{
    QStringList out = knownCaptions(list);
    for (const QString &item : CaptionFields) {
        if (!out.contains(item))
            out.append(item);
    }
    return out;
}

// Документ ядра плюс параметры, которые нужны только приложению и хранятся у пользователя. Приоритет: значение
// из профиля пользователя, затем значение ядра (старые ядра и тесты), затем значение по умолчанию.
QJsonObject withClientSettings(QJsonObject settings)
{
    const ClientSettings client;
    const auto text = [&](const QString &key, const QJsonObject &from, const QString &fallback) {
        return client.contains(key) ? client.string(key, fallback) : from.value(key).toString(fallback);
    };
    const auto flag = [&](const QString &key, const QJsonObject &from, bool fallback) {
        return client.contains(key) ? client.boolean(key, fallback) : from.value(key).toBool(fallback);
    };
    settings.insert(QStringLiteral("theme"), text(QStringLiteral("theme"), settings, QStringLiteral("github-dark")));
    settings.insert(QStringLiteral("icon_theme"), text(QStringLiteral("icon_theme"), settings, QStringLiteral("flat")));
    settings.insert(QStringLiteral("kaomoji_enabled"), flag(QStringLiteral("kaomoji_enabled"), settings, true));
    settings.insert(QStringLiteral("expand"), flag(QStringLiteral("expand"), settings, false));

    QJsonObject display = settings.value(QStringLiteral("display")).toObject();
    const QStringList captions = client.contains(QStringLiteral("host_captions"))
                                     ? client.stringList(QStringLiteral("host_captions"), {QStringLiteral("name")})
                                     : (display.contains(QStringLiteral("host_captions"))
                                            ? fromArray(display.value(QStringLiteral("host_captions")))
                                            : QStringList{QStringLiteral("name")});
    const QStringList order = client.contains(QStringLiteral("host_caption_order"))
                                  ? client.stringList(QStringLiteral("host_caption_order"), CaptionFields)
                                  : fromArray(display.value(QStringLiteral("host_caption_order")));
    display.insert(QStringLiteral("host_captions"), toArray(knownCaptions(captions)));
    display.insert(QStringLiteral("host_caption_order"), toArray(knownOrder(order)));
    const QString userMode = text(QStringLiteral("user_mode"), display, QStringLiteral("login"));
    display.insert(QStringLiteral("user_mode"),
                   QStringList{QStringLiteral("login"), QStringLiteral("full"), QStringLiteral("both")}.contains(userMode)
                       ? userMode : QStringLiteral("login"));
    const QString groupOrder = text(QStringLiteral("group_order"), display, QStringLiteral("added"));
    display.insert(QStringLiteral("group_order"),
                   groupOrder == QLatin1String("name") ? groupOrder : QStringLiteral("added"));
    display.insert(QStringLiteral("tooltip_info_on_ping"), flag(QStringLiteral("tooltip_info_on_ping"), display, false));
    // Поля подсказки хоста выбирает пользователь (меню «Информация в тултипе хоста»); пока выбора нет, окно берёт набор по умолчанию.
    if (client.contains(QStringLiteral("tooltip_fields")))
        display.insert(QStringLiteral("tooltip_fields"), toArray(client.stringList(QStringLiteral("tooltip_fields"))));
    // Сбор сведений при пинге - выбор этого пользователя: программа просит ядро собирать их подпиской.
    display.insert(QStringLiteral("query_info_on_ping"), flag(QStringLiteral("query_info_on_ping"), display, false));
    settings.insert(QStringLiteral("display"), display);
    return settings;
}

} // namespace

CoreData::CoreData(CoreConnection *connection, QObject *parent) : QObject(parent), m_connection(connection)
{
    connect(connection, &CoreConnection::resyncRequired, this, &CoreData::reload);
    connect(connection, &CoreConnection::eventReceived, this, [this](const QJsonObject &event) {
        const QString type = event.value(QStringLiteral("type")).toString();
        if (type == QLatin1String("settings.changed")) {
            reload();
        } else if (type == QLatin1String("credentials.changed") && !m_draft && m_connection->isConnected()) {
            const QString scope = event.value(QStringLiteral("data")).toObject().value(QStringLiteral("scope")).toString();
            if (scope.isEmpty()) {
                reloadCredentials(HostsScope);
                reloadCredentials(CamerasScope);
            } else {
                reloadCredentials(scope);
            }
        }
    });
}

void CoreData::reload()
{
    if (m_draft || !m_connection->isConnected())
        return;
    m_connection->get(QStringLiteral("/settings"), this, [this](const ApiResult &result) {
        if (!result.ok)
            return;
        setSettings(result.object());
    });
    reloadCredentials(HostsScope);
    reloadCredentials(CamerasScope);
}

void CoreData::reloadCredentials(const QString &scope)
{
    m_connection->request(QByteArrayLiteral("GET"), QStringLiteral("/credentials"), QJsonValue(),
                          {{QStringLiteral("scope"), scope}}, this, [this, scope](const ApiResult &result) {
        if (!result.ok)
            return;
        QJsonObject set = result.object();
        if (!set.contains(QStringLiteral("scope")))
            set.insert(QStringLiteral("scope"), scope);
        setCredentials(set);
    });
}

void CoreData::applyClientSettings()
{
    if (!m_loaded)
        return;  // документа ядра ещё нет: профиль наложится при его получении
    setSettings(m_coreSettings);
}

void CoreData::setSettings(const QJsonObject &settings)
{
    m_coreSettings = settings;
    m_settings = withClientSettings(settings);
    m_loaded = true;
    emit settingsChanged();
}

void CoreData::setCredentials(const QJsonObject &credentials)
{
    QString scope = credentials.value(QStringLiteral("scope")).toString();
    if (scope.isEmpty())
        scope = HostsScope;
    QJsonObject set = credentials;
    set.insert(QStringLiteral("scope"), scope);
    m_credentials.insert(scope, set);
    emit credentialsChanged();
}

QJsonArray CoreData::credentials(const QString &scope) const
{
    return m_credentials.value(scope).value(QStringLiteral("items")).toArray();
}

QString CoreData::defaultCredentialIid(const QString &scope) const
{
    return m_credentials.value(scope).value(QStringLiteral("default_iid")).toString();
}

std::optional<QJsonObject> CoreData::credential(const QString &iid, const QString &scope) const
{
    if (iid.isEmpty())
        return std::nullopt;
    for (const QJsonValue &value : credentials(scope)) {
        const QJsonObject item = value.toObject();
        if (item.value(QStringLiteral("iid")).toString() == iid)
            return item;
    }
    return std::nullopt;
}

QString CoreData::credentialLabel(const QJsonObject &item, const QString &empty)
{
    QString text = item.value(QStringLiteral("name")).toString();
    if (text.isEmpty())
        text = item.value(QStringLiteral("login")).toString();
    return text.isEmpty() ? empty : text;
}

int CoreData::sshPort() const
{
    const int port = section(QStringLiteral("ssh")).value(QStringLiteral("port")).toInt();
    return port > 0 ? port : 22;
}

} // namespace dno
