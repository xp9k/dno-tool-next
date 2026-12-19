#pragma once

#include <QJsonObject>

namespace dno::protocol {

inline QJsonObject setupVnc(const QString &server, int port, const QString &password, bool passwordLogin)
{
    return {{QStringLiteral("vnc_server"), server},
            {QStringLiteral("vnc_port"), port},
            {QStringLiteral("vnc_password"), password},
            {QStringLiteral("vnc_password_login"), passwordLogin}};
}

} // namespace dno::protocol
