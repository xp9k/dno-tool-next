#pragma once

#include <QByteArray>
#include <QString>

namespace dno {

// Ответ брокера службы (core/service/broker.py, протокол 1).
struct BrokerReply {
    // Точка входа найдена и ответила JSON; false - брокера нет (служба без него, старая версия, сбой связи).
    bool reachable = false;
    bool ok = false;
    // starting | ready | none
    QString state;
    int retryMs = 250;
    QString errorCode;
    QString errorMessage;
    // Для state = ready: где API службы и токен runtime пользователя.
    QString host;
    int port = 0;
    QString token;
    QString instanceId;
    QString user;
    bool machineRights = false;
};

// Точка входа брокера: DNO_BROKER_ENDPOINT, иначе /run/dno-tool/broker.sock (Linux) или
// \\.\pipe\dno-core-broker (Windows).
QString brokerEndpoint();

// Один запрос брокеру ("connect", "status", "release"). Блокирует поток на время обмена: ответ приходит
// за миллисекунды (долгое открытие данных идёт в службе, клиент опрашивает повторными запросами).
BrokerReply requestBroker(const QString &operation, int timeoutMs = 2000);

// Разбор ответа (общий код, проверяется тестами без сети).
BrokerReply parseBrokerReply(const QByteArray &line);

} // namespace dno
