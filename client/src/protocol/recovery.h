#pragma once

#include <QJsonObject>
#include <QStringList>

namespace recovery {
enum Command { Status, Install, Rollback, Remove, Boot, Iso, Connect };
inline const QString imageMode = QStringLiteral("recovery");
inline const QString isoPercent = QStringLiteral("percent");
inline const QString route = QStringLiteral("/recovery");
// Экран хоста на порту VNC: в разное время там отвечают kmsvnc системы, консоль DNO Recovery и
// установщик ISO; окно отличает их по имени экрана в ServerInit.
inline const QString consoleDesktop = QStringLiteral("DNO Recovery");
inline const QString installerDesktop = QStringLiteral("DNO Install");
inline const QString espPartuuid = QStringLiteral("esp_partuuid");
inline const QString bootOnly = QStringLiteral("boot_only");
inline const QString waiting = QStringLiteral("waiting");
// Задания DNO Recovery: идущие состояния записи и хода в Recovery (checking), итоги-ошибки.
inline const QStringList jobActiveStates = {QStringLiteral("scheduled"), QStringLiteral("rebooting"),
                                            QStringLiteral("checking"), QStringLiteral("running")};
inline const QStringList jobProblemStates = {QStringLiteral("failed"), QStringLiteral("interrupted"),
                                             QStringLiteral("expired")};
inline const QString jobAction = QStringLiteral("recovery_job");

struct Target {
    QString device, partuuid, fstype;
    qint64 free, required;
    bool current, needsBootEntry;
    QString reason;

    static Target fromResult(const QJsonObject &result)
    {
        const auto target = result.value(QStringLiteral("target")).toObject();
        return {target.value(QStringLiteral("device")).toString(), target.value(QStringLiteral("partuuid")).toString(),
                target.value(QStringLiteral("fstype")).toString(), target.value(QStringLiteral("free")).toInteger(),
                target.value(QStringLiteral("required")).toInteger(), target.value(QStringLiteral("current")).toBool(),
                target.value(bootOnly).toBool(), target.value(QStringLiteral("reason")).toString()};
    }

    bool eligible() const
    {
        return !current && reason.isEmpty() && !device.isEmpty() && !partuuid.isEmpty()
               && fstype == QLatin1String("vfat") && (needsBootEntry || (required > 0 && free >= required));
    }
};
inline const QStringList commands = {QStringLiteral("recovery_status"), QStringLiteral("recovery_install"),
    QStringLiteral("recovery_rollback"), QStringLiteral("recovery_remove"),
    QStringLiteral("agent_enter"), QStringLiteral("recovery_iso"), QStringLiteral("recovery_connect")};
}
