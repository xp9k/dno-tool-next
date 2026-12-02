#include "protocol/configfile.h"

#include <QBuffer>
#include <QDataStream>
#include <QDir>
#include <QFile>
#include <QFileDevice>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QMap>
#include <QSaveFile>
#include <QStringList>
#include <QVariant>

namespace dno::configfile {

namespace {

QString readText(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    QByteArray data = file.readAll();
    if (data.startsWith("\xEF\xBB\xBF"))
        data.remove(0, 3);
    return QString::fromUtf8(data);
}

QStringList splitLines(const QString &text)
{
    QStringList lines = text.split(QLatin1Char('\n'));
    for (QString &line : lines) {
        if (line.endsWith(QLatin1Char('\r')))
            line.chop(1);
    }
    if (!lines.isEmpty() && lines.last().isEmpty())
        lines.removeLast();
    return lines;
}

bool isHeader(const QString &trimmed)
{
    return trimmed.startsWith(QLatin1Char('[')) && trimmed.endsWith(QLatin1Char(']'));
}

QJsonValue decode(const QString &raw)
{
    const QString text = raw.trimmed();
    if (text.isEmpty())
        return QString();
    // Литерал JSON (число, true/false/null, строка, список, объект) или просто строка.
    QJsonParseError error;
    const QJsonDocument document = QJsonDocument::fromJson("[" + text.toUtf8() + "]", &error);
    if (error.error == QJsonParseError::NoError && document.array().size() == 1)
        return document.array().first();
    return text;
}

// --- QSettings::Format -------------------------------------------------------------------

bool isClientSection(const QString &name)
{
    return name == QLatin1String("ui") || name.startsWith(QLatin1String("ui."));
}

bool looksLikeJson(const QString &text)
{
    QJsonParseError error;
    const QJsonDocument document = QJsonDocument::fromJson("[" + text.toUtf8() + "]", &error);
    return error.error == QJsonParseError::NoError && document.array().size() == 1;
}

QString encodeString(const QString &text)
{
    const bool quote = text != text.trimmed() || text.contains(QLatin1Char('\n')) || text.contains(QLatin1Char('\r'))
                       || text.startsWith(QLatin1Char('@')) || (!text.isEmpty() && looksLikeJson(text));
    if (!quote)
        return text;
    const QByteArray json = QJsonDocument(QJsonArray{text}).toJson(QJsonDocument::Compact);
    return QString::fromUtf8(json.mid(1, json.size() - 2));
}

QString encodeVariant(const QVariant &value)
{
    switch (value.typeId()) {
    case QMetaType::QString:
        return encodeString(value.toString());
    case QMetaType::Bool:
        return value.toBool() ? QStringLiteral("true") : QStringLiteral("false");
    case QMetaType::Int:
    case QMetaType::UInt:
    case QMetaType::LongLong:
    case QMetaType::ULongLong:
        return QString::number(value.toLongLong());
    case QMetaType::Double:
    case QMetaType::Float:
        return QString::number(value.toDouble(), 'g', 17);
    case QMetaType::QVariantList: {
        // Список скаляров (числа, строки, bool) - массив JSON; со вложенными значениями - ниже, с точными типами.
        const QVariantList items = value.toList();
        bool simple = true;
        for (const QVariant &item : items) {
            switch (item.typeId()) {
            case QMetaType::QString:
            case QMetaType::Bool:
            case QMetaType::Int:
            case QMetaType::UInt:
            case QMetaType::LongLong:
            case QMetaType::ULongLong:
            case QMetaType::Double:
                break;
            default:
                simple = false;
            }
        }
        if (simple) {
            const QByteArray json = QJsonDocument(QJsonArray{QJsonArray::fromVariantList(items)}).toJson(QJsonDocument::Compact);
            return QString::fromUtf8(json.mid(1, json.size() - 2));
        }
        break;
    }
    case QMetaType::QStringList: {
        // Список строк - массив JSON: читается и правится вручную.
        QJsonArray array;
        for (const QString &item : value.toStringList())
            array.append(item);
        const QByteArray json = QJsonDocument(QJsonArray{array}).toJson(QJsonDocument::Compact);
        return QString::fromUtf8(json.mid(1, json.size() - 2));
    }
    default:
        break;
    }
    // Словари, списки, QByteArray и прочее - с точными типами.
    QByteArray bytes;
    QDataStream stream(&bytes, QIODevice::WriteOnly);
    stream.setVersion(QDataStream::Qt_6_0);
    stream << value;
    return QStringLiteral("@Variant(") + QString::fromLatin1(bytes.toBase64()) + QLatin1Char(')');
}

QVariant decodeVariant(const QString &raw)
{
    const QString text = raw.trimmed();
    if (text.startsWith(QLatin1String("@Variant(")) && text.endsWith(QLatin1Char(')'))) {
        QByteArray bytes = QByteArray::fromBase64(text.mid(9, text.size() - 10).toLatin1());
        QDataStream stream(&bytes, QIODevice::ReadOnly);
        stream.setVersion(QDataStream::Qt_6_0);
        QVariant value;
        stream >> value;
        return stream.status() == QDataStream::Ok ? value : QVariant();
    }
    const QJsonValue json = decode(text);
    if (json.isDouble()) {
        const double number = json.toDouble();
        // Целое число остаётся целым (проверки типа в окнах ждут Int или LongLong).
        if (number == static_cast<double>(static_cast<qint64>(number)) && qAbs(number) < 9e15)
            return QVariant::fromValue<qlonglong>(static_cast<qint64>(number));
        return number;
    }
    return json.toVariant();
}

bool readFormat(QIODevice &device, QSettings::SettingsMap &map)
{
    QByteArray data = device.readAll();
    if (data.startsWith("\xEF\xBB\xBF"))
        data.remove(0, 3);
    QString section;
    for (const QString &line : splitLines(QString::fromUtf8(data))) {
        const QString trimmed = line.trimmed();
        if (trimmed.isEmpty() || trimmed.startsWith(QLatin1Char('#')) || trimmed.startsWith(QLatin1Char(';')))
            continue;
        if (isHeader(trimmed)) {
            section = trimmed.mid(1, trimmed.size() - 2).trimmed();
            continue;
        }
        const qsizetype equals = trimmed.indexOf(QLatin1Char('='));
        if (equals <= 0 || !isClientSection(section))
            continue;
        const QString key = trimmed.left(equals).trimmed();
        const QString group = section.mid(3);  // "ui.<группа>" -> "<группа>", "ui" -> ""
        map.insert(group.isEmpty() ? key : group + QLatin1Char('/') + key, decodeVariant(trimmed.mid(equals + 1)));
    }
    return true;
}

bool writeFormat(QIODevice &device, const QSettings::SettingsMap &map)
{
    QString path;
    if (auto *file = qobject_cast<QFileDevice *>(&device))
        path = file->fileName();
    const QString original = path.isEmpty() ? QString() : readText(path);
    const QString newline = original.contains(QLatin1String("\r\n")) ? QStringLiteral("\r\n") : QStringLiteral("\n");
    // Чужие разделы остаются как есть, разделы клиента собираются заново из карты.
    QStringList kept;
    bool skipping = false;
    for (const QString &line : splitLines(original)) {
        const QString trimmed = line.trimmed();
        if (isHeader(trimmed))
            skipping = isClientSection(trimmed.mid(1, trimmed.size() - 2).trimmed());
        if (!skipping)
            kept.append(line);
    }
    while (!kept.isEmpty() && kept.last().trimmed().isEmpty())
        kept.removeLast();
    QMap<QString, QStringList> sections;
    for (auto it = map.cbegin(); it != map.cend(); ++it) {
        const qsizetype slash = it.key().indexOf(QLatin1Char('/'));
        const QString section = slash < 0 ? QStringLiteral("ui") : QStringLiteral("ui.") + it.key().left(slash);
        const QString key = slash < 0 ? it.key() : it.key().mid(slash + 1);
        if (key.isEmpty() || key.contains(QLatin1Char('=')) || key.contains(QLatin1Char('\n')))
            continue;
        sections[section].append(key + QLatin1Char('=') + encodeVariant(it.value()));
    }
    for (auto it = sections.cbegin(); it != sections.cend(); ++it) {
        if (!kept.isEmpty())
            kept.append(QString());
        kept.append(QLatin1Char('[') + it.key() + QLatin1Char(']'));
        kept += it.value();
    }
    const QByteArray out = (kept.isEmpty() ? QString() : kept.join(newline) + newline).toUtf8();
    return device.write(out) == out.size();
}

} // namespace

QSettings::Format settingsFormat()
{
    static const QSettings::Format format = QSettings::registerFormat(QStringLiteral("conf"), readFormat, writeFormat);
    return format;
}

QJsonValue value(const QString &path, const QString &section, const QString &key)
{
    QString current;
    const QString prefix = key + QLatin1Char('=');
    for (const QString &line : splitLines(readText(path))) {
        const QString trimmed = line.trimmed();
        if (isHeader(trimmed)) {
            current = trimmed.mid(1, trimmed.size() - 2).trimmed();
        } else if (current == section && trimmed.startsWith(prefix)) {
            return decode(trimmed.mid(prefix.size()));
        }
    }
    return QJsonValue::Undefined;
}

bool setValue(const QString &path, const QString &section, const QString &key, const QString &text, QString *error)
{
    QStringList lines = splitLines(readText(path));
    const QString entry = key + QLatin1Char('=') + text;
    const QString prefix = key + QLatin1Char('=');
    qsizetype start = -1;
    for (qsizetype i = 0; i < lines.size(); ++i) {
        if (lines[i].trimmed() == QLatin1Char('[') + section + QLatin1Char(']')) {
            start = i;
            break;
        }
    }
    if (start < 0) {
        if (!lines.isEmpty() && !lines.last().trimmed().isEmpty())
            lines.append(QString());
        lines << QLatin1Char('[') + section + QLatin1Char(']') << entry;
    } else {
        qsizetype end = lines.size();
        for (qsizetype i = start + 1; i < lines.size(); ++i) {
            if (lines[i].trimmed().startsWith(QLatin1Char('['))) {
                end = i;
                break;
            }
        }
        qsizetype found = -1;
        for (qsizetype i = start + 1; i < end; ++i) {
            if (lines[i].trimmed().startsWith(prefix)) {
                found = i;
                break;
            }
        }
        if (found >= 0)
            lines[found] = entry;
        else
            lines.insert(end, entry);
    }
    QByteArray original;
    {
        QFile file(path);
        if (file.open(QIODevice::ReadOnly))
            original = file.readAll();
    }
    const QString newline = original.contains("\r\n") ? QStringLiteral("\r\n") : QStringLiteral("\n");
    QDir().mkpath(QFileInfo(path).absolutePath());
    QSaveFile out(path);
    if (!out.open(QIODevice::WriteOnly)) {
        if (error)
            *error = out.errorString();
        return false;
    }
    out.write((lines.join(newline) + newline).toUtf8());
    if (!out.commit()) {
        if (error)
            *error = out.errorString();
        return false;
    }
    return true;
}

} // namespace dno::configfile
