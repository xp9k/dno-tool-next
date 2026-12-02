#pragma once

#include <QString>

#include <optional>

namespace dno {

// Содержимое run/core.json (модель Discovery в protocol/models.py).
struct Discovery {
    QString instanceId;
    qint64 pid = 0;
    QString host;
    int port = 0;
    int apiVersion = 0;
    QString version;
    double startedAt = 0;
};

// Прочитать файл обнаружения; nullopt, если файла нет или он повреждён.
std::optional<Discovery> readDiscovery(const QString &base);
// Прочитать токен; nullopt, если файла нет или он пуст.
std::optional<QString> readToken(const QString &base);

} // namespace dno
