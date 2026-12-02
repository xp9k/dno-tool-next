#pragma once

// Контракт API на стороне C++. Источник истины - docs/API.md и пакет protocol (Python):
// изменение API правится в обоих местах.

namespace dno::protocol {

inline constexpr int ApiVersion = 1;
inline constexpr const char *ApiPrefix = "/api/v1";

namespace event {
inline constexpr const char *Hello = "hello";
inline constexpr const char *Resync = "resync";
inline constexpr const char *HostsChanged = "hosts.changed";
inline constexpr const char *StatusChanged = "status.changed";
inline constexpr const char *CoreShutdown = "core.shutdown";
inline constexpr const char *CommandsChanged = "commands.changed";
// События заданий: job.started, job.host, job.output (без seq), job.result, job.finished.
inline constexpr const char *JobPrefix = "job.";
inline constexpr const char *ThumbnailFrame = "thumbnail.frame";
inline constexpr const char *FeatureResult = "feature.result";
// Данные инструментов (core/storage/tooldata.py): {namespace, keys[, iids][, tables]}.
inline constexpr const char *StorageChanged = "storage.changed";
inline constexpr const char *StorageReloaded = "storage.reloaded";
} // namespace event

// Коды закрытия потока событий.
inline constexpr int WsCloseGoingAway = 1001;     // ядро завершается
inline constexpr int WsCloseUnauthorized = 4001;  // неверный токен
inline constexpr int WsCloseOverflow = 4008;      // клиент не успевал читать

} // namespace dno::protocol
