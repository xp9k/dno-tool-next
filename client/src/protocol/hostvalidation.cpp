#include "protocol/hostvalidation.h"

#include <QJsonValue>
#include <QRegularExpression>
#include <QStringList>

#include <cmath>

namespace dno::protocol {

namespace {

bool containsSpace(const QString &text)
{
    for (const QChar ch : text) {
        if (ch.isSpace())
            return true;
    }
    return false;
}

// Поле задано: null равносилен отсутствию.
bool present(const QJsonValue &value)
{
    return !value.isUndefined() && !value.isNull();
}

// JSON не различает целые и дробные: допустимо только целое 1..65535.
bool isPort(const QJsonValue &value)
{
    const double number = value.toDouble(-1);
    return value.isDouble() && std::floor(number) == number && number >= 1 && number <= 65535;
}

QString describe(const QJsonValue &value)
{
    if (value.isDouble())
        return QString::number(value.toDouble());
    if (value.isString())
        return QStringLiteral("«%1»").arg(value.toString());
    if (value.isBool())
        return value.toBool() ? QStringLiteral("true") : QStringLiteral("false");
    return QStringLiteral("не число");
}

} // namespace

const QStringList &hostFieldOrder()
{
    static const QStringList fields{
        QStringLiteral("iid"),          QStringLiteral("name"),     QStringLiteral("host"),
        QStringLiteral("port"),         QStringLiteral("credential_iid"), QStringLiteral("mac_address"),
        QStringLiteral("vnc_port"),     QStringLiteral("thumbnail_backend"),
        QStringLiteral("use_sudo"),     QStringLiteral("locale"),
    };
    return fields;
}

QString validateHost(const QJsonObject &host)
{
    for (auto it = host.constBegin(); it != host.constEnd(); ++it) {
        if (!hostFieldOrder().contains(it.key()))
            return QStringLiteral("Поле %1 не поддерживается").arg(it.key());
    }

    const QJsonValue name = host.value(QStringLiteral("name"));
    if (!name.isString())
        return QStringLiteral("Поле name обязательно и должно быть строкой");

    const QJsonValue address = host.value(QStringLiteral("host"));
    const QString trimmed = address.toString().trimmed();
    if (!address.isString() || trimmed.isEmpty())
        return QStringLiteral("Адрес хоста не может быть пустым");
    if (containsSpace(trimmed))
        return QStringLiteral("Адрес хоста содержит пробел: «%1»").arg(address.toString());

    const QJsonValue port = host.value(QStringLiteral("port"));
    if (present(port) && !isPort(port))
        return QStringLiteral("Недопустимый порт: %1").arg(describe(port));

    const QJsonValue mac = host.value(QStringLiteral("mac_address"));
    if (present(mac)) {
        static const QRegularExpression pattern(QStringLiteral(
            "^([0-9A-Fa-f]{2}:){5}[0-9A-Fa-f]{2}$|^([0-9A-Fa-f]{2}-){5}[0-9A-Fa-f]{2}$"));
        if (!mac.isString() || (!mac.toString().isEmpty() && !pattern.match(mac.toString()).hasMatch()))
            return QStringLiteral("Недопустимый MAC-адрес: %1").arg(describe(mac));
    }

    const QJsonValue iid = host.value(QStringLiteral("iid"));
    if (present(iid) && (!iid.isString() || iid.toString().isEmpty()))
        return QStringLiteral("iid должен быть непустой строкой");

    const QJsonValue credential = host.value(QStringLiteral("credential_iid"));
    if (present(credential) && (!credential.isString() || credential.toString().isEmpty()))
        return QStringLiteral("credential_iid должен быть непустой строкой");

    const QJsonValue vncPort = host.value(QStringLiteral("vnc_port"));
    if (present(vncPort) && !isPort(vncPort))
        return QStringLiteral("Недопустимый порт VNC: %1").arg(describe(vncPort));

    static const QStringList backends{QStringLiteral("veyon"), QStringLiteral("vnc")};
    const QJsonValue backend = host.value(QStringLiteral("thumbnail_backend"));
    if (present(backend) && !(backend.isString() && backends.contains(backend.toString())))
        return QStringLiteral("Неизвестный источник миниатюр: %1").arg(describe(backend));

    const QJsonValue useSudo = host.value(QStringLiteral("use_sudo"));
    if (present(useSudo) && !useSudo.isBool())
        return QStringLiteral("use_sudo должен быть true или false");

    const QJsonValue locale = host.value(QStringLiteral("locale"));
    if (present(locale) && !locale.isString())
        return QStringLiteral("locale должен быть строкой");

    return {};
}

QString validateFolderName(const QString &name)
{
    if (name.trimmed().isEmpty())
        return QStringLiteral("Имя папки не может быть пустым");
    if (name.contains(QLatin1Char('\n')) || name.contains(QLatin1Char('\r')))
        return QStringLiteral("Имя папки не может содержать перевод строки");
    return {};
}

} // namespace dno::protocol
