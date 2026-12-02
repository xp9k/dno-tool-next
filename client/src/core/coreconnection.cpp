#include "core/coreconnection.h"

#include "core/sessionuser.h"

#include "core/servicecontrol.h"
#include "core/storagelocation.h"
#include "protocol/protocol.h"

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QUrl>
#include <QUuid>
#include <QWebSocket>

#include <algorithm>
#include <array>

namespace dno {

namespace {

constexpr std::array<int, 5> BackoffSec{2, 4, 8, 16, 30};

QString encodeQuery(const CoreConnection::Query &query)
{
    // Ключи и значения кодируются полностью: иначе «+» и «&» в именах папок
    // сервер прочитал бы как пробел и разделитель.
    QStringList parts;
    for (const auto &[key, value] : query) {
        parts << QString::fromLatin1(QUrl::toPercentEncoding(key)) + QLatin1Char('=')
                     + QString::fromLatin1(QUrl::toPercentEncoding(value));
    }
    return parts.join(QLatin1Char('&'));
}

QByteArray bearer(const QString &token)
{
    return QByteArrayLiteral("Bearer ") + token.toUtf8();
}

} // namespace

CoreConnection::CoreConnection(QString base, std::optional<CoreLauncher> launcher,
                               QObject *parent)
    : QObject(parent), m_base(std::move(base)), m_launcher(std::move(launcher)),
      m_nam(new QNetworkAccessManager(this))
{
    // Идентификатор запуска клиента: к нему ядро привязывает подписки (X-Client-Id).
    m_clientId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    m_clock.start();
    m_retryTimer.setSingleShot(true);
    connect(&m_retryTimer, &QTimer::timeout, this, &CoreConnection::locate);
    m_serviceWatch.setInterval(ServiceWatchMs);
    connect(&m_serviceWatch, &QTimer::timeout, this, &CoreConnection::checkServiceHandover);
}

CoreConnection::~CoreConnection()
{
    m_retryTimer.stop();
    if (m_ws) {
        // Сигналы сокета при уничтожении не должны попасть в полуразрушенный объект.
        m_ws->disconnect(this);
        m_ws->abort();
    }
}

// --- Публичный интерфейс -----------------------------------------------------

void CoreConnection::start()
{
    if (m_state != State::Stopped)
        return;
    setState(State::Connecting, QStringLiteral("Подключение к ядру..."));
    m_serviceWatch.start();
    locate();
}

void CoreConnection::stop()
{
    setState(State::Stopped, QStringLiteral("Отключено"));
    m_retryTimer.stop();
    m_serviceWatch.stop();
    ++m_locateGeneration;
    if (QWebSocket *ws = m_ws) {
        m_ws = nullptr;
        ws->close();
        ws->deleteLater();
    }
}

void CoreConnection::get(const QString &path, QObject *context, Callback callback)
{
    request(QByteArrayLiteral("GET"), path, QJsonValue(), {}, context, std::move(callback));
}

QNetworkRequest CoreConnection::webSocketRequest(const QString &path) const
{
    if (!isConnected() || !m_discovery)
        return {};
    QUrl url;
    url.setScheme(QStringLiteral("ws"));
    url.setHost(m_discovery->host);
    url.setPort(m_discovery->port);
    url.setPath(QLatin1String(protocol::ApiPrefix) + path, QUrl::DecodedMode);
    QNetworkRequest req(url);
    req.setRawHeader("Authorization", bearer(m_token));
    req.setRawHeader("X-Client-Id", m_clientId.toLatin1());
    if (const unsigned uid = sessionuser::clientUid())
        req.setRawHeader("X-Client-Uid", QByteArray::number(uid));
    return req;
}

void CoreConnection::request(const QByteArray &method, const QString &path,
                             const QJsonValue &body, const Query &query, QObject *context,
                             Callback callback, int timeoutMs)
{
    const QPointer<QObject> guard(context);
    const bool hasContext = context != nullptr;
    auto deliver = [guard, hasContext, callback](const ApiResult &result) {
        if (!callback || (hasContext && guard.isNull()))
            return;
        callback(result);
    };

    if (!m_discovery || m_token.isEmpty()) {
        QTimer::singleShot(0, this, [deliver] {
            ApiResult result;
            result.code = QStringLiteral("offline");
            result.message = QStringLiteral("Нет связи с ядром");
            deliver(result);
        });
        return;
    }

    QUrl url(baseUrl(*m_discovery) + QLatin1String(protocol::ApiPrefix) + path);
    if (!query.isEmpty())
        url.setQuery(encodeQuery(query), QUrl::StrictMode);
    QNetworkRequest req(url);
    req.setTransferTimeout(timeoutMs);
    req.setRawHeader("Authorization", bearer(m_token));
    req.setRawHeader("X-Client-Id", m_clientId.toLatin1());
    // Ядро от root создаёт файлы клиента от имени этого пользователя.
    if (const unsigned uid = sessionuser::clientUid())
        req.setRawHeader("X-Client-Uid", QByteArray::number(uid));
    QByteArray payload;
    if (body.isObject() || body.isArray()) {
        req.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));
        payload = body.isObject() ? QJsonDocument(body.toObject()).toJson(QJsonDocument::Compact)
                                  : QJsonDocument(body.toArray()).toJson(QJsonDocument::Compact);
    }
    QNetworkReply *reply = m_nam->sendCustomRequest(req, method, payload);
    connect(reply, &QNetworkReply::finished, this, [reply, deliver] {
        reply->deleteLater();
        deliver(parseReply(reply));
    });
}

// --- Поиск ядра --------------------------------------------------------------

QString CoreConnection::baseUrl(const Discovery &discovery)
{
    return QStringLiteral("http://%1:%2").arg(discovery.host).arg(discovery.port);
}

void CoreConnection::locate()
{
    if (m_state == State::Stopped)
        return;
    const int generation = ++m_locateGeneration;
    const std::optional<Discovery> discovery = readDiscovery(m_base);
    if (!discovery) {
        coreMissing(QStringLiteral("файл обнаружения не найден"));
        return;
    }
    if (m_handingOver && discovery->instanceId == m_handoverInstance) {
        // Своё ядро ещё завершается: к нему не подключаемся, ждём службу.
        coreMissing(QStringLiteral("своё ядро завершается"));
        return;
    }
    // Токен каталога данных: нужен только для разбора ответа; в службе токен выдаёт брокер.
    m_brokerToken.clear();
    checkHealth(*discovery, generation, QString());
}

void CoreConnection::checkHealth(const Discovery &discovery, int generation, const QString &token)
{
    QNetworkRequest req(
        QUrl(baseUrl(discovery) + QLatin1String(protocol::ApiPrefix) + QStringLiteral("/health")));
    req.setTransferTimeout(HealthTimeoutMs);
    // Со своим токеном ответит runtime пользователя (в службе), без него - системный.
    if (!token.isEmpty())
        req.setRawHeader("Authorization", bearer(token));
    QNetworkReply *reply = m_nam->get(req);
    const Discovery found = discovery;
    connect(reply, &QNetworkReply::finished, this,
            [this, reply, found, generation] { onHealth(reply, found, generation); });
}

void CoreConnection::onHealth(QNetworkReply *reply, const Discovery &discovery, int generation)
{
    reply->deleteLater();
    if (generation != m_locateGeneration || m_state == State::Stopped)
        return;
    if (reply->error() != QNetworkReply::NoError) {
        if (!m_brokerToken.isEmpty()) {
            // Служба открыла данные, но не отвечает: до следующей попытки работаем со своим ядром.
            m_brokerToken.clear();
            m_brokerBlockedUntil = m_clock.elapsed() + 60'000;
        }
        coreMissing(QStringLiteral("ядро не отвечает (%1)").arg(reply->errorString()));
        return;
    }
    const QJsonObject health = QJsonDocument::fromJson(reply->readAll()).object();
    if (health.value(QStringLiteral("instance_id")).toString() != discovery.instanceId) {
        // На порту отвечает другой процесс: файл обнаружения устарел.
        coreMissing(QStringLiteral("файл обнаружения устарел"));
        return;
    }
    const int apiVersion = health.value(QStringLiteral("api_version")).toInt();
    if (apiVersion != protocol::ApiVersion) {
        fail(QStringLiteral("Версия API ядра %1, клиенту нужна %2")
                 .arg(apiVersion)
                 .arg(protocol::ApiVersion));
        return;
    }
    const std::optional<QString> token =
        m_brokerToken.isEmpty() ? readToken(m_base) : std::optional<QString>(m_brokerToken);
    if (!token) {
        coreMissing(QStringLiteral("нет токена ядра"));
        return;
    }
    m_spawnDeadline.reset();
    m_serviceDeadline.reset();
    m_brokerDeadline.reset();
    m_coreMode = health.value(QStringLiteral("mode")).toString();
    m_coreStorage = health.value(QStringLiteral("storage")).toString();
    if (m_handingOver) {
        m_handingOver = false;
        if (m_coreMode == QLatin1String("owned")) {
            // Перейти на службу не удалось (брокер не открыл данные, служба не отвечает): до перезапуска
            // программы своё ядро, чтобы не гонять его туда и обратно.
            m_preferOwnCore = true;
            emit notice(QStringLiteral("Не удалось перейти на службу ядра: программа работает со своим ядром"));
        }
    }
    m_machineRights = health.value(QStringLiteral("machine_rights")).toBool(true);
    if (m_instanceId != discovery.instanceId)
        m_lastSeq.reset();  // другой экземпляр ядра: номера событий начинаются заново
    m_discovery = discovery;
    m_token = *token;
    openEvents();
}

QString CoreConnection::targetText() const
{
    if (m_state == State::Connecting)
        return QStringLiteral("подключение…");
    if (m_state != State::Connected)
        return QStringLiteral("нет связи");
    const QString kind = m_coreMode == QLatin1String("service") ? QStringLiteral("служба")
                         : m_coreMode == QLatin1String("owned") ? QStringLiteral("своё ядро")
                                                                : QStringLiteral("отдельное ядро");
    return kind + (m_coreStorage == QLatin1String("system") ? QStringLiteral(", системные данные")
                                                            : QStringLiteral(", пользовательские данные"));
}

void CoreConnection::coreMissing(const QString &reason)
{
    const qint64 now = m_clock.elapsed();
    if (m_spawnDeadline) {
        if (now < *m_spawnDeadline) {
            m_retryTimer.start(SpawnPollMs);
            return;
        }
        m_spawnDeadline.reset();
        scheduleRetry(QStringLiteral("Ядро не запустилось: %1").arg(reason));
        return;
    }
    if (m_serviceDeadline) {
        if (now < *m_serviceDeadline) {
            m_retryTimer.start(SpawnPollMs);
            return;
        }
        m_serviceDeadline.reset();
        scheduleRetry(QStringLiteral("Служба ядра не отвечает: %1").arg(reason));
        return;
    }
    if (m_launcher && !m_launcher->isSystem() && (m_brokerDeadline || now >= m_brokerBlockedUntil)
        && qEnvironmentVariableIsEmpty("DNO_NO_BROKER")) {
        // Работающая служба открывает данные пользователя сама (брокер). Клиент администратора получает от неё
        // токен администратора: те же данные и маршруты, плюс изменение параметров машины.
        if (askBroker(now))
            return;
    }
    if (m_launcher && m_launcher->isSystem()) {
        // Демон ядра - системная служба: пока она работает или включена, своё ядро не нужно.
        const CoreServiceState service = queryCoreService();
        switch (planForService(service, m_preferOwnCore)) {
        case CorePlan::WaitService:
            waitForService(now, QStringLiteral("Ожидание службы ядра..."));
            return;
        case CorePlan::LaunchService: {
            QString error;
            if (startCoreService(&error)) {
                waitForService(now, QStringLiteral("Запуск службы ядра..."));
                return;
            }
            emit notice(QStringLiteral("Служба ядра не запустилась (%1): ядро работает, пока открыта программа")
                            .arg(error));
            break;
        }
        case CorePlan::SpawnOwn:
        case CorePlan::UseBroker: // только без прав администратора, а здесь они есть (isAdmin по умолчанию)
            break;
        }
    }
    QString detail = reason;
    const bool canSpawn = m_launcher && (!m_spawnedAt || now - *m_spawnedAt >= RespawnIntervalMs);
    if (canSpawn) {
        QString error;
        if (m_launcher->spawn(&error)) {
            m_spawnedAt = now;
            m_spawnDeadline = now + SpawnWaitMs;
            setState(connectingState(), QStringLiteral("Запуск ядра..."));
            m_retryTimer.start(SpawnPollMs);
            return;
        }
        detail = error;
    }
    scheduleRetry(QStringLiteral("Нет связи с ядром: %1").arg(detail));
}

void CoreConnection::checkServiceHandover()
{
    if (m_state != State::Connected || m_coreMode != QLatin1String("owned") || !m_launcher || m_preferOwnCore
        || m_handingOver || m_clock.elapsed() < m_handoverBlockedUntil)
        return;
    const CoreServiceState service = queryCoreService();
    if (!service.installed || !service.ours || !service.running || service.stopping)
        return;
    m_handingOver = true;
    m_handoverInstance = m_discovery ? m_discovery->instanceId : QString();
    m_handoverBlockedUntil = m_clock.elapsed() + HandoverBackoffMs;
    emit notice(QStringLiteral("Служба ядра запущена: программа переходит на неё"));
    // Своё ядро завершается; поток событий закроется, и обычный поиск ядра подключит программу к службе
    // (системные данные - напрямую, пользовательские - через брокер).
    request(QByteArrayLiteral("POST"), QStringLiteral("/system/shutdown"), QJsonValue(), {}, this,
            [this](const ApiResult &result) {
                if (!result.ok)
                    m_handingOver = false;
            });
}

bool CoreConnection::askBroker(qint64 now)
{
    const CoreServiceState service = queryCoreService();
    if (planForService(service, m_preferOwnCore, false) != CorePlan::UseBroker) {
        const bool stopped = service.installed && service.ours && !service.running && service.autostart
                             && !m_preferOwnCore;
        if (stopped && isAdministrator() && m_brokerDeadline) {
            // Служба запущена, но систему ещё не показывает её работающей.
            if (now < *m_brokerDeadline) {
                setState(connectingState(), QStringLiteral("Запуск службы ядра..."));
                m_retryTimer.start(SpawnPollMs);
                return true;
            }
            m_brokerDeadline.reset();
            m_brokerBlockedUntil = now + 60'000;
            emit notice(QStringLiteral("Служба ядра не запустилась вовремя: программа работает со своим ядром"));
            return false;
        }
        if (stopped && isAdministrator()) {
            // Программа с правами администратора запускает включённую службу сама.
            QString error;
            if (startCoreService(&error)) {
                m_brokerDeadline = now + ServiceWaitMs;
                setState(connectingState(), QStringLiteral("Запуск службы ядра..."));
                m_retryTimer.start(SpawnPollMs);
                return true;
            }
            emit notice(QStringLiteral("Служба ядра не запустилась (%1): программа работает со своим ядром").arg(error));
            m_brokerBlockedUntil = now + 60'000;
            return false;
        }
        m_brokerDeadline.reset();
        if (stopped && !isAdministrator())
            emit notice(QStringLiteral("Служба ядра остановлена: запустить её может только администратор. "
                                       "Программа работает со своим ядром"));
        return false;
    }
    const BrokerReply reply = requestBroker(QStringLiteral("connect"));
    if (!reply.reachable) {
        if (m_brokerDeadline && now < *m_brokerDeadline) {
            // Служба только что запущена: точка входа брокера ещё не открыта.
            setState(connectingState(), QStringLiteral("Запуск службы ядра..."));
            m_retryTimer.start(SpawnPollMs);
            return true;
        }
        m_brokerDeadline.reset();
        m_brokerBlockedUntil = now + 60'000;
        return false;
    }
    if (!reply.ok && reply.errorCode == QLatin1String("data_locked")) {
        // Данные ещё держит завершающееся своё ядро программы: ждём, а не возвращаемся к нему.
        if (!m_brokerDeadline)
            m_brokerDeadline = now + ServiceWaitMs;
        if (now < *m_brokerDeadline) {
            setState(connectingState(), QStringLiteral("Ожидание освобождения данных пользователя..."));
            m_retryTimer.start(500);
            return true;
        }
    }
    if (!reply.ok) {
        m_brokerDeadline.reset();
        m_brokerBlockedUntil = now + 60'000;
        emit notice(QStringLiteral("Служба не открыла данные пользователя (%1): программа работает со своим ядром")
                        .arg(reply.errorMessage.isEmpty() ? reply.errorCode : reply.errorMessage));
        return false;
    }
    if (reply.state == QLatin1String("starting")) {
        if (!m_brokerDeadline)
            m_brokerDeadline = now + ServiceWaitMs;
        if (now >= *m_brokerDeadline) {
            m_brokerDeadline.reset();
            m_brokerBlockedUntil = now + 60'000;
            emit notice(QStringLiteral("Служба долго открывает данные пользователя: программа работает со своим ядром"));
            return false;
        }
        setState(connectingState(), QStringLiteral("Открытие данных пользователя в службе..."));
        m_retryTimer.start(qBound(100, reply.retryMs, 2000));
        return true;
    }
    if (reply.state != QLatin1String("ready") || reply.token.isEmpty() || reply.port <= 0) {
        m_brokerDeadline.reset();
        m_brokerBlockedUntil = now + 60'000;
        return false;
    }
    Discovery discovery;
    discovery.host = reply.host;
    discovery.port = reply.port;
    discovery.instanceId = reply.instanceId;
    m_brokerToken = reply.token;
    checkHealth(discovery, ++m_locateGeneration, reply.token);
    return true;
}

void CoreConnection::waitForService(qint64 now, const QString &text)
{
    m_serviceDeadline = now + ServiceWaitMs;
    setState(connectingState(), text);
    m_retryTimer.start(SpawnPollMs);
}

CoreConnection::State CoreConnection::connectingState() const
{
    return m_instanceId.isEmpty() ? State::Connecting : State::Reconnecting;
}

void CoreConnection::scheduleRetry(const QString &message)
{
    const int index = std::min<int>(m_attempt, static_cast<int>(BackoffSec.size()) - 1);
    const int delay = BackoffSec[static_cast<size_t>(index)];
    ++m_attempt;
    setState(State::Reconnecting, QStringLiteral("%1. Повтор через %2 с").arg(message).arg(delay));
    m_retryTimer.start(delay * 1000);
}

void CoreConnection::fail(const QString &message)
{
    setState(State::Failed, message);
    m_retryTimer.start(BackoffSec.back() * 1000);
}

// --- Поток событий -----------------------------------------------------------

void CoreConnection::openEvents()
{
    if (QWebSocket *old = m_ws) {
        // Обработчики старого сокета сверяются с m_ws и ничего не сделают.
        m_ws = nullptr;
        old->abort();
        old->deleteLater();
    }
    QUrl url(QStringLiteral("ws://%1:%2%3/events")
                 .arg(m_discovery->host)
                 .arg(m_discovery->port)
                 .arg(QLatin1String(protocol::ApiPrefix)));
    if (m_lastSeq)
        url.setQuery(QStringLiteral("since=%1").arg(*m_lastSeq));
    QNetworkRequest req(url);
    req.setRawHeader("Authorization", bearer(m_token));
    req.setRawHeader("X-Client-Id", m_clientId.toLatin1());
    // Ядро, запущенное программой, работает, пока жив хотя бы один подключённый клиент.
    req.setRawHeader("X-Client-Pid", QByteArray::number(QCoreApplication::applicationPid()));
    if (const unsigned uid = sessionuser::clientUid())
        req.setRawHeader("X-Client-Uid", QByteArray::number(uid));

    auto *ws = new QWebSocket(QString(), QWebSocketProtocol::VersionLatest, this);
    connect(ws, &QWebSocket::textMessageReceived, this,
            [this, ws](const QString &text) { onMessage(ws, text); });
    connect(ws, &QWebSocket::disconnected, this, [this, ws] { onSocketClosed(ws); });
    // Неудачное открытие может прийти только ошибкой, без disconnected.
    connect(ws, &QWebSocket::errorOccurred, this, [this, ws](QAbstractSocket::SocketError) {
        if (ws->state() == QAbstractSocket::UnconnectedState)
            onSocketClosed(ws);
    });
    m_ws = ws;
    ws->open(req);
}

void CoreConnection::onSocketClosed(QWebSocket *socket)
{
    if (socket != m_ws)
        return;
    const int code = static_cast<int>(socket->closeCode());
    m_ws = nullptr;
    socket->deleteLater();
    if (m_state == State::Stopped)
        return;
    m_discovery.reset();
    m_token.clear();
    scheduleRetry(code == protocol::WsCloseGoingAway ? QStringLiteral("Ядро завершило работу")
                                                      : QStringLiteral("Связь с ядром потеряна"));
}

void CoreConnection::onMessage(QWebSocket *socket, const QString &text)
{
    if (socket != m_ws)
        return;
    const QJsonDocument doc = QJsonDocument::fromJson(text.toUtf8());
    if (!doc.isObject())
        return;
    const QJsonObject event = doc.object();
    const QString type = event.value(QStringLiteral("type")).toString();
    const QJsonValue seqValue = event.value(QStringLiteral("seq"));
    const qint64 seq = static_cast<qint64>(seqValue.toDouble());

    if (type == QLatin1String(protocol::event::Hello)) {
        const QJsonObject data = event.value(QStringLiteral("data")).toObject();
        const QString instance = data.value(QStringLiteral("instance_id")).toString();
        const bool resumed = m_lastSeq.has_value() && instance == m_instanceId;
        m_instanceId = instance;
        m_attempt = 0;
        setState(State::Connected, QStringLiteral("Подключено к ядру"));
        if (!resumed) {
            m_lastSeq = seq;
            emit resyncRequired();
        }
        emit streamOpened();
        return;
    }
    if (type == QLatin1String(protocol::event::Resync)) {
        m_lastSeq = seq;
        emit resyncRequired();
        return;
    }
    if (seqValue.isDouble()) {
        if (m_lastSeq && seq <= *m_lastSeq)
            return;
        m_lastSeq = seq;
    }
    emit eventReceived(event);
}

// --- Ответы ------------------------------------------------------------------

ApiResult CoreConnection::parseReply(QNetworkReply *reply)
{
    ApiResult result;
    result.status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    const QByteArray raw = reply->readAll();
    if (!raw.isEmpty()) {
        const QJsonDocument doc = QJsonDocument::fromJson(raw);
        if (doc.isObject())
            result.data = doc.object();
        else if (doc.isArray())
            result.data = doc.array();
    }
    if (result.status == 0) {
        result.code = QStringLiteral("offline");
        result.message = QStringLiteral("Нет связи с ядром: %1").arg(reply->errorString());
        return result;
    }
    if (result.status >= 200 && result.status < 300) {
        result.ok = true;
        return result;
    }
    const QJsonObject error = result.object().value(QStringLiteral("error")).toObject();
    result.code = error.value(QStringLiteral("code")).toString(QStringLiteral("internal"));
    result.message = error.value(QStringLiteral("message"))
                         .toString(QStringLiteral("Ошибка ядра (%1)").arg(result.status));
    for (auto it = error.begin(); it != error.end(); ++it) {
        if (it.key() != QLatin1String("code") && it.key() != QLatin1String("message"))
            result.extra.insert(it.key(), it.value());
    }
    return result;
}

void CoreConnection::setState(State state, const QString &text)
{
    m_state = state;
    m_stateText = text;
    emit stateChanged(state, text);
}

} // namespace dno
