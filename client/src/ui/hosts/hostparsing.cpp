#include "ui/hosts/hostparsing.h"

#include <QHostAddress>
#include <QRegularExpression>

namespace dno {

namespace {

bool parseAddress(const QString &text, QHostAddress *out)
{
    QHostAddress address;
    if (!address.setAddress(text.trimmed()))
        return false;
    *out = address;
    return true;
}

bool isV4(const QHostAddress &address)
{
    return address.protocol() == QAbstractSocket::IPv4Protocol;
}

QString formatError(const QString &text)
{
    return QStringLiteral("Неверный формат IP:\n'%1' does not appear to be an IPv4 or IPv6 address").arg(text);
}

} // namespace

std::optional<QStringList> parseIpRange(const QString &input, int maxAddresses, ParseError *error)
{
    auto fail = [error](const QString &title, const QString &text) -> std::optional<QStringList> {
        if (error)
            *error = {title, text};
        return std::nullopt;
    };
    const QString text = input.trimmed();
    if (text.isEmpty())
        return fail(QStringLiteral("Ошибка"), QStringLiteral("Введите IP-адрес, подсеть или диапазон."));

    if (text.contains(QLatin1Char('/'))) {
        const QPair<QHostAddress, int> subnet = QHostAddress::parseSubnet(text);
        if (subnet.first.isNull() || !isV4(subnet.first))
            return fail(QStringLiteral("Ошибка парсинга"), QStringLiteral("Неверный формат подсети:\n%1").arg(text));
        const int prefix = subnet.second;
        const quint32 base = subnet.first.toIPv4Address() & (prefix == 0 ? 0u : (~0u << (32 - prefix)));
        if (prefix == 32)
            return QStringList{QHostAddress(base).toString()};
        if (prefix == 31)
            return QStringList{QHostAddress(base).toString(), QHostAddress(base + 1).toString()};
        const quint64 hosts = (quint64(1) << (32 - prefix)) - 2;
        if (maxAddresses > 0 && hosts > quint64(maxAddresses))
            return fail(QStringLiteral("Слишком много адресов"),
                        QStringLiteral("Подсеть содержит %1 адресов.\nМаксимум - %2. Укажите более узкую подсеть.")
                            .arg(hosts)
                            .arg(maxAddresses));
        QStringList out;
        for (quint64 i = 1; i <= hosts; ++i)
            out.append(QHostAddress(base + quint32(i)).toString());
        return out;
    }

    if (text.contains(QLatin1Char('-'))) {
        const QString left = text.section(QLatin1Char('-'), 0, 0).trimmed();
        const QString right = text.section(QLatin1Char('-'), 1).trimmed();
        if (right.contains(QLatin1Char('.'))) {
            QHostAddress start, end;
            if (!parseAddress(left, &start))
                return fail(QStringLiteral("Ошибка парсинга"), formatError(left));
            if (!parseAddress(right, &end))
                return fail(QStringLiteral("Ошибка парсинга"), formatError(right));
            if (start.protocol() != end.protocol())
                return fail(QStringLiteral("Ошибка"), QStringLiteral("IP-адреса должны быть одной версии."));
            if (!isV4(start))
                return fail(QStringLiteral("Ошибка"), QStringLiteral("Диапазон IPv6 не поддерживается."));
            const quint32 a = start.toIPv4Address(), b = end.toIPv4Address();
            if (a > b)
                return fail(QStringLiteral("Ошибка"), QStringLiteral("Начальный IP не может быть больше конечного."));
            const quint64 count = quint64(b) - a + 1;
            if (maxAddresses > 0 && count > quint64(maxAddresses))
                return fail(QStringLiteral("Слишком много адресов"),
                            QStringLiteral("Диапазон содержит %1 адресов.\nМаксимум - %2.").arg(count).arg(maxAddresses));
            QStringList out;
            for (quint64 v = a; v <= b; ++v)
                out.append(QHostAddress(quint32(v)).toString());
            return out;
        }
        bool ok = false;
        const int endOctet = right.toInt(&ok);
        if (!ok)
            return fail(QStringLiteral("Ошибка парсинга"),
                        QStringLiteral("После дефиса ожидается число или полный IP-адрес:\n%1").arg(text));
        if (endOctet < 0 || endOctet > 255)
            return fail(QStringLiteral("Ошибка"), QStringLiteral("Октет должен быть от 0 до 255, получено: %1").arg(endOctet));
        QHostAddress base;
        if (!parseAddress(left, &base))
            return fail(QStringLiteral("Ошибка парсинга"), formatError(left));
        if (!isV4(base))
            return fail(QStringLiteral("Ошибка"), QStringLiteral("Короткий формат (N-M) поддерживается только для IPv4."));
        const quint32 start = base.toIPv4Address();
        const int baseOctet = int(start & 0xFF);
        if (endOctet < baseOctet)
            return fail(QStringLiteral("Ошибка"), QStringLiteral("Конечный октет (%1) должен быть >= начального (%2).")
                                                        .arg(endOctet)
                                                        .arg(baseOctet));
        QStringList out;
        for (int v = baseOctet; v <= endOctet; ++v)
            out.append(QHostAddress((start & 0xFFFFFF00u) | quint32(v)).toString());
        if (maxAddresses > 0 && out.size() > maxAddresses)
            return fail(QStringLiteral("Слишком много адресов"),
                        QStringLiteral("Диапазон содержит %1 адресов.\nМаксимум - %2.").arg(out.size()).arg(maxAddresses));
        return out;
    }

    QHostAddress single;
    if (!parseAddress(text, &single))
        return fail(QStringLiteral("Ошибка парсинга"), QStringLiteral("Неверный формат IP-адреса.\n\n"
                                                                     "Используйте форматы:\n"
                                                                     "  192.168.1.0/24\n"
                                                                     "  192.168.1.1-15\n"
                                                                     "  192.168.1.1-192.168.1.254"));
    return QStringList{single.toString()};
}

std::optional<int> countIpRange(const QString &input)
{
    const QString text = input.trimmed();
    if (text.isEmpty())
        return std::nullopt;
    // Подсчёт без генерации больших списков: лимит 1024.
    ParseError error;
    const std::optional<QStringList> ips = parseIpRange(text, 1024, &error);
    if (!ips)
        return std::nullopt;
    return static_cast<int>(ips->size());
}

bool isValidHostName(const QString &host)
{
    if (host.isEmpty())
        return false;
    static const QRegularExpression ipv4(QStringLiteral("^(\\d{1,3}\\.){3}\\d{1,3}$"));
    if (ipv4.match(host).hasMatch()) {
        for (const QString &part : host.split(QLatin1Char('.')))
            if (part.toInt() > 255)
                return false;
        return true;
    }
    if (host.startsWith(QLatin1Char('[')) && host.endsWith(QLatin1Char(']')))
        return true;
    static const QRegularExpression hostname(QStringLiteral(
        "^[a-zA-Z0-9]([a-zA-Z0-9\\-]{0,61}[a-zA-Z0-9])?(\\.[a-zA-Z0-9]([a-zA-Z0-9\\-]{0,61}[a-zA-Z0-9])?)*$"));
    if (hostname.match(host).hasMatch())
        return true;
    return host.compare(QLatin1String("localhost"), Qt::CaseInsensitive) == 0
           || host.compare(QLatin1String("localhost.localdomain"), Qt::CaseInsensitive) == 0;
}

namespace {

std::optional<QJsonObject> fromParts(const QStringList &parts, int sshPort)
{
    if (parts.isEmpty() || parts.first().isEmpty())
        return std::nullopt;
    QString name = parts.value(0);
    const QString host = parts.size() > 1 && !parts.at(1).isEmpty() ? parts.at(1) : parts.at(0);
    int port = sshPort;
    if (parts.size() > 2 && !parts.at(2).isEmpty()) {
        bool ok = false;
        const int value = parts.at(2).toInt(&ok);
        if (ok)
            port = value;
    }
    if (name.isEmpty())
        name = host;
    if (!isValidHostName(host))
        return std::nullopt;
    QJsonObject device{{QStringLiteral("name"), name}, {QStringLiteral("host"), host}};
    if (port != sshPort && port > 0)
        device.insert(QStringLiteral("port"), port);
    if (parts.size() > 3 && !parts.at(3).isEmpty())
        device.insert(QStringLiteral("mac_address"), parts.at(3));
    return device;
}

QStringList splitTrimmed(const QString &line, const QString &sep)
{
    QStringList parts;
    for (const QString &part : line.split(sep))
        parts.append(part.trimmed());
    return parts;
}

} // namespace

std::optional<QJsonObject> parseDeviceLine(const QString &input, int sshPort)
{
    const QString line = input.trimmed();
    if (line.isEmpty())
        return std::nullopt;
    if (line.contains(QLatin1Char(',')))
        return fromParts(splitTrimmed(line, QStringLiteral(",")), sshPort);
    if (line.contains(QLatin1Char(':')) && !line.startsWith(QLatin1Char('[')) && line.count(QLatin1Char(':')) <= 4)
        return fromParts(splitTrimmed(line, QStringLiteral(":")), sshPort);
    if (line.contains(QLatin1Char(';')))
        return fromParts(splitTrimmed(line, QStringLiteral(";")), sshPort);
    if (line.contains(QLatin1Char('\t')))
        return fromParts(splitTrimmed(line, QStringLiteral("\t")), sshPort);
    if (line.contains(QStringLiteral("  ")))
        return fromParts(line.split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts), sshPort);
    if (isValidHostName(line))
        return QJsonObject{{QStringLiteral("name"), line}, {QStringLiteral("host"), line}};
    return std::nullopt;
}

} // namespace dno
