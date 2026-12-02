#pragma once

#include "core/apiresult.h"
#include "core/brokerclient.h"
#include "core/corelauncher.h"
#include "core/discovery.h"

#include <QElapsedTimer>
#include <QJsonObject>
#include <QList>
#include <QNetworkRequest>
#include <QObject>
#include <QPair>
#include <QPointer>
#include <QTimer>

#include <functional>
#include <optional>

class QNetworkAccessManager;
class QNetworkReply;
class QWebSocket;

namespace dno {

// Соединение клиента с ядром.
//
// Всё работает в GUI-потоке на QNetworkAccessManager и QWebSocket: запросы
// асинхронные, собственных потоков нет.
//
// Порядок подключения:
// 1. Прочитать core/core.json и проверить GET /health (тот же instance_id, та же
//    версия API).
// 2. Если ядра нет:
//    - системные данные: работающую службу ядра ждать до ServiceWaitMs, включённую
//      (автозапуск), но остановленную - запустить и ждать; не установленная или
//      отключённая служба - своё ядро (planForService);
//    - пользовательские данные - всегда своё ядро.
//    Своё ядро запускается не чаще раза в RespawnIntervalMs, файл обнаружения ждётся до
//    SpawnWaitMs; ядро живёт, пока работает программа (--owner-pid, X-Client-Pid).
// 3. Открыть поток событий с токеном. После hello состояние Connected.
//
// Обрыв - переподключение через 2, 4, 8, 16, 30 с. Номер последнего события
// сохраняется: тот же экземпляр ядра дошлёт пропущенное, иначе придёт resync.
class CoreConnection : public QObject
{
    Q_OBJECT

public:
    enum class State { Stopped, Connecting, Connected, Reconnecting, Failed };
    Q_ENUM(State)

    using Callback = std::function<void(const ApiResult &)>;
    using Query = QList<QPair<QString, QString>>;

    static constexpr int RequestTimeoutMs = 10'000;
    static constexpr int HealthTimeoutMs = 2'000;
    static constexpr int SpawnWaitMs = 15'000;
    static constexpr int SpawnPollMs = 300;
    static constexpr int RespawnIntervalMs = 30'000;
    // Служба запускается и ждёт блокировку данных у ядра, которое их отдаёт, до 30 с.
    static constexpr int ServiceWaitMs = 45'000;
    // Как часто программа со своим ядром смотрит, не запустилась ли служба.
    static constexpr int ServiceWatchMs = 3'000;
    // Пауза между попытками перейти на службу.
    static constexpr int HandoverBackoffMs = 60'000;

    // launcher пустой - ядро не запускать, только подключаться.
    explicit CoreConnection(QString base, std::optional<CoreLauncher> launcher,
                            QObject *parent = nullptr);
    ~CoreConnection() override;

    State state() const { return m_state; }
    bool isConnected() const { return m_state == State::Connected; }
    QString stateText() const { return m_stateText; }
    QString instanceId() const { return m_instanceId; }
    QString clientId() const { return m_clientId; }
    // Как запущено подключённое ядро: "service", "owned" (программой), "standalone".
    QString coreMode() const { return m_coreMode; }
    // Каталог данных ядра: "user" (пользовательские) или "system" (системные).
    QString coreStorage() const { return m_coreStorage; }
    // Короткое описание цели подключения для заголовков окон: «служба, системные данные», «своё ядро,
    // пользовательские данные», «подключение…» или «нет связи».
    QString targetText() const;
    // Можно ли этому клиенту менять параметры машины, веб, ноды и службу. Пользователь службы (данные
    // открыты брокером) - нет: окна показывают их только для просмотра.
    bool canManageMachine() const { return m_machineRights; }
    // Данные пользователя открыты в службе через брокер (а не своим ядром программы).
    bool isBrokered() const { return !m_brokerToken.isEmpty(); }
    // Человек остановил включённую службу: до её запуска программа работает со своим ядром.
    void setPreferOwnCore(bool prefer) { m_preferOwnCore = prefer; }
    bool prefersOwnCore() const { return m_preferOwnCore; }

    void start();
    // Закрыть соединение; ядро, запущенное программой, завершится вместе с ней.
    void stop();

    // Запрос к API. Колбэк вызывается в GUI-потоке; если context удалён до ответа,
    // колбэк не вызывается. body - объект или массив JSON, пустое значение - без тела.
    // timeoutMs - срок без данных от ядра (долгие операции ядра, например загрузка с сервера).
    void request(const QByteArray &method, const QString &path, const QJsonValue &body,
                 const Query &query, QObject *context, Callback callback, int timeoutMs = RequestTimeoutMs);
    void get(const QString &path, QObject *context, Callback callback);
    // Запрос WebSocket к API ядра (туннели окон): адрес ws:// с префиксом API и заголовки
    // авторизации. Пустой адрес - ядро не подключено. Сокет открывает окно в своём потоке.
    QNetworkRequest webSocketRequest(const QString &path) const;

signals:
    void stateChanged(dno::CoreConnection::State state, const QString &text);
    void eventReceived(const QJsonObject &event);
    void resyncRequired();
    // Поток событий открыт (после каждого hello): подписки нужно отправить заново.
    void streamOpened();
    // Предупреждение о выборе ядра (служба не запустилась и т. п.) для строки состояния.
    void notice(const QString &text);

private:
    void locate();
    void onHealth(QNetworkReply *reply, const Discovery &discovery, int generation);
    void coreMissing(const QString &reason);
    // Своё ядро работает, а служба запустилась: своё ядро завершается, программа переходит на службу.
    void checkServiceHandover();
    void scheduleRetry(const QString &message);
    void fail(const QString &message);
    void openEvents();
    void onSocketClosed(QWebSocket *socket);
    void onMessage(QWebSocket *socket, const QString &text);
    void setState(State state, const QString &text);
    State connectingState() const;
    void waitForService(qint64 now, const QString &text);
    // Данные пользователя в работающей службе: true - запрос принят (ждём ответ или идёт проверка),
    // false - брокера нет или он отказал, дальше своё ядро.
    bool askBroker(qint64 now);
    void checkHealth(const Discovery &discovery, int generation, const QString &token);
    static QString baseUrl(const Discovery &discovery);
    static ApiResult parseReply(QNetworkReply *reply);

    QString m_base;
    std::optional<CoreLauncher> m_launcher;
    QNetworkAccessManager *m_nam = nullptr;
    QWebSocket *m_ws = nullptr;
    std::optional<Discovery> m_discovery;
    QString m_token;
    QString m_instanceId;
    QString m_clientId;
    std::optional<qint64> m_lastSeq;
    State m_state = State::Stopped;
    QString m_stateText;
    int m_attempt = 0;
    int m_locateGeneration = 0;
    QElapsedTimer m_clock;
    std::optional<qint64> m_spawnedAt;
    std::optional<qint64> m_spawnDeadline;
    std::optional<qint64> m_serviceDeadline;
    bool m_preferOwnCore = false;
    // Токен runtime пользователя от брокера (пусто - токен читается из каталога данных).
    QString m_brokerToken;
    std::optional<qint64> m_brokerDeadline;
    qint64 m_brokerBlockedUntil = 0;
    bool m_machineRights = true;
    QString m_coreMode;
    QString m_coreStorage;
    QTimer m_retryTimer;
    // Наблюдение за службой, пока работает своё ядро программы.
    QTimer m_serviceWatch;
    bool m_handingOver = false;
    QString m_handoverInstance;
    qint64 m_handoverBlockedUntil = 0;
};

} // namespace dno
