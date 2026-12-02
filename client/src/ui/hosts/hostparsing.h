#pragma once

#include <QJsonObject>
#include <QString>
#include <QStringList>

#include <optional>

namespace dno {

// Разбор диапазона IP:
// CIDR (192.168.1.0/24), короткий (192.168.1.1-15, только IPv4), полный
// (192.168.1.1-192.168.1.254), одиночный адрес. При ошибке - заголовок и текст
// сообщения и nullopt.
struct ParseError {
    QString title;
    QString text;
};
std::optional<QStringList> parseIpRange(const QString &text, int maxAddresses, ParseError *error);
// Быстрый подсчёт для подписи «Будет добавлено устройств: N» (без генерации списка).
std::optional<int> countIpRange(const QString &text);

// Строка списка хостов (перетаскивание текста и .txt на дерево):
// «хост», «имя,хост,порт,mac», «имя:хост:порт:mac»,
// разделители «;», табуляция, два пробела. Порт, равный общему SSH-порту, не пишется.
std::optional<QJsonObject> parseDeviceLine(const QString &line, int sshPort);
bool isValidHostName(const QString &host);

} // namespace dno
