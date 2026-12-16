#include "vnc/rfb.h"

#include <QRect>
#include <QStringDecoder>
#include <QUuid>
#include <QtEndian>

#include <zlib.h>

#include <array>
#include <cstring>

namespace dno::vnc {

const PixelFormat PixelFormat32{32, 24, 255, 255, 255, 16, 8, 0};
const PixelFormat PixelFormat16{16, 16, 31, 63, 31, 11, 5, 0};

namespace {

void putU8(QByteArray &out, int value)
{
    out.append(char(value & 0xFF));
}

void putU16(QByteArray &out, int value)
{
    out.append(char((value >> 8) & 0xFF));
    out.append(char(value & 0xFF));
}

void putU32(QByteArray &out, quint32 value)
{
    out.append(char((value >> 24) & 0xFF));
    out.append(char((value >> 16) & 0xFF));
    out.append(char((value >> 8) & 0xFF));
    out.append(char(value & 0xFF));
}

quint16 getU16(const char *p)
{
    return quint16((quint8(p[0]) << 8) | quint8(p[1]));
}

quint32 getU32(const char *p)
{
    return (quint32(quint8(p[0])) << 24) | (quint32(quint8(p[1])) << 16) | (quint32(quint8(p[2])) << 8) |
           quint32(quint8(p[3]));
}

QString printable(const QString &text)
{
    QString result;
    result.reserve(text.size());
    for (const QChar ch : text) {
        if (ch.isPrint())
            result.append(ch);
    }
    return result;
}

// Чтение из буфера с позиции; нехватка данных проверяется до чтения (has).
struct Cursor {
    const QByteArray &buffer;
    int pos;

    bool has(qint64 size) const { return qint64(buffer.size()) - pos >= size; }
    quint8 u8() { return quint8(buffer.at(pos++)); }
    quint16 u16()
    {
        const quint16 value = getU16(buffer.constData() + pos);
        pos += 2;
        return value;
    }
    quint32 u32()
    {
        const quint32 value = getU32(buffer.constData() + pos);
        pos += 4;
        return value;
    }
    QByteArray bytes(int size)
    {
        QByteArray value = buffer.mid(pos, size);
        pos += size;
        return value;
    }
    const char *ptr() const { return buffer.constData() + pos; }
};

// --- DES (только шифрование блока, для VNC Auth) -----------------------------------------------

const quint8 kIp[64] = {58, 50, 42, 34, 26, 18, 10, 2,  60, 52, 44, 36, 28, 20, 12, 4,  62, 54, 46, 38, 30, 22,
                        14, 6,  64, 56, 48, 40, 32, 24, 16, 8,  57, 49, 41, 33, 25, 17, 9,  1,  59, 51, 43, 35,
                        27, 19, 11, 3,  61, 53, 45, 37, 29, 21, 13, 5,  63, 55, 47, 39, 31, 23, 15, 7};
const quint8 kFp[64] = {40, 8,  48, 16, 56, 24, 64, 32, 39, 7,  47, 15, 55, 23, 63, 31, 38, 6,  46, 14, 54, 22,
                        62, 30, 37, 5,  45, 13, 53, 21, 61, 29, 36, 4,  44, 12, 52, 20, 60, 28, 35, 3,  43, 11,
                        51, 19, 59, 27, 34, 2,  42, 10, 50, 18, 58, 26, 33, 1,  41, 9,  49, 17, 57, 25};
const quint8 kE[48] = {32, 1,  2,  3,  4,  5,  4,  5,  6,  7,  8,  9,  8,  9,  10, 11,
                       12, 13, 12, 13, 14, 15, 16, 17, 16, 17, 18, 19, 20, 21, 20, 21,
                       22, 23, 24, 25, 24, 25, 26, 27, 28, 29, 28, 29, 30, 31, 32, 1};
const quint8 kP[32] = {16, 7, 20, 21, 29, 12, 28, 17, 1,  15, 23, 26, 5,  18, 31, 10,
                       2,  8, 24, 14, 32, 27, 3,  9,  19, 13, 30, 6,  22, 11, 4,  25};
const quint8 kPc1[56] = {57, 49, 41, 33, 25, 17, 9,  1,  58, 50, 42, 34, 26, 18, 10, 2,  59, 51, 43,
                         35, 27, 19, 11, 3,  60, 52, 44, 36, 63, 55, 47, 39, 31, 23, 15, 7,  62, 54,
                         46, 38, 30, 22, 14, 6,  61, 53, 45, 37, 29, 21, 13, 5,  28, 20, 12, 4};
const quint8 kPc2[48] = {14, 17, 11, 24, 1,  5,  3,  28, 15, 6,  21, 10, 23, 19, 12, 4,
                         26, 8,  16, 7,  27, 20, 13, 2,  41, 52, 31, 37, 47, 55, 30, 40,
                         51, 45, 33, 48, 44, 49, 39, 56, 34, 53, 46, 42, 50, 36, 29, 32};
const quint8 kShifts[16] = {1, 1, 2, 2, 2, 2, 2, 2, 1, 2, 2, 2, 2, 2, 2, 1};
const quint8 kSbox[8][64] = {
    {14, 4,  13, 1, 2,  15, 11, 8,  3,  10, 6,  12, 5,  9,  0, 7, 0, 15, 7,  4,  14, 2,  13, 1,  10, 6, 12, 11,
     9,  5,  3,  8, 4,  1,  14, 8,  13, 6,  2,  11, 15, 12, 9, 7, 3, 10, 5,  0,  15, 12, 8,  2,  4,  9, 1,  7,
     5,  11, 3,  14, 10, 0, 6,  13},
    {15, 1,  8,  14, 6,  11, 3,  4,  9,  7, 2,  13, 12, 0, 5,  10, 3,  13, 4,  7,  15, 2,
     8,  14, 12, 0,  1,  10, 6,  9,  11, 5, 0,  14, 7,  11, 10, 4, 13, 1,  5,  8,  12, 6,
     9,  3,  2,  15, 13, 8,  10, 1,  3,  15, 4, 2,  11, 6,  7,  12, 0,  5,  14, 9},
    {10, 0,  9,  14, 6,  3,  15, 5,  1,  13, 12, 7,  11, 4,  2,  8,  13, 7,  0,  9,  3,  4,
     6,  10, 2,  8,  5,  14, 12, 11, 15, 1,  13, 6,  4,  9,  8,  15, 3,  0,  11, 1,  2,  12,
     5,  10, 14, 7,  1,  10, 13, 0,  6,  9,  8,  7,  4,  15, 14, 3,  11, 5,  2,  12},
    {7,  13, 14, 3,  0,  6,  9,  10, 1,  2,  8,  5,  11, 12, 4,  15, 13, 8,  11, 5,  6,  15,
     0,  3,  4,  7,  2,  12, 1,  10, 14, 9,  10, 6,  9,  0,  12, 11, 7,  13, 15, 1,  3,  14,
     5,  2,  8,  4,  3,  15, 0,  6,  10, 1,  13, 8,  9,  4,  5,  11, 12, 7,  2,  14},
    {2,  12, 4,  1,  7,  10, 11, 6,  8,  5,  3,  15, 13, 0,  14, 9,  14, 11, 2,  12, 4,  7,
     13, 1,  5,  0,  15, 10, 3,  9,  8,  6,  4,  2,  1,  11, 10, 13, 7,  8,  15, 9,  12, 5,
     6,  3,  0,  14, 11, 8,  12, 7,  1,  14, 2,  13, 6,  15, 0,  9,  10, 4,  5,  3},
    {12, 1,  10, 15, 9,  2,  6,  8,  0,  13, 3,  4,  14, 7,  5,  11, 10, 15, 4,  2,  7,  12,
     9,  5,  6,  1,  13, 14, 0,  11, 3,  8,  9,  14, 15, 5,  2,  8,  12, 3,  7,  0,  4,  10,
     1,  13, 11, 6,  4,  3,  2,  12, 9,  5,  15, 10, 11, 14, 1,  7,  6,  0,  8,  13},
    {4,  11, 2,  14, 15, 0,  8,  13, 3,  12, 9,  7,  5,  10, 6,  1,  13, 0,  11, 7,  4,  9,
     1,  10, 14, 3,  5,  12, 2,  15, 8,  6,  1,  4,  11, 13, 12, 3,  7,  14, 10, 15, 6,  8,
     0,  5,  9,  2,  6,  11, 13, 8,  1,  4,  10, 7,  9,  5,  0,  15, 14, 2,  3,  12},
    {13, 2,  8,  4,  6,  15, 11, 1,  10, 9,  3,  14, 5,  0,  12, 7,  1,  15, 13, 8,  10, 3,
     7,  4,  12, 5,  6,  11, 0,  14, 9,  2,  7,  11, 4,  1,  9,  12, 14, 2,  0,  6,  10, 13,
     15, 3,  5,  8,  2,  1,  14, 7,  4,  10, 8,  13, 15, 12, 9,  0,  3,  5,  6,  11},
};

// Перестановка битов: table - номера битов входа (1 - старший из inBits).
quint64 permute(quint64 value, int inBits, const quint8 *table, int outBits)
{
    quint64 result = 0;
    for (int i = 0; i < outBits; ++i)
        result = (result << 1) | ((value >> (inBits - table[i])) & 1);
    return result;
}

quint64 bytesToU64(const char *data)
{
    quint64 value = 0;
    for (int i = 0; i < 8; ++i)
        value = (value << 8) | quint8(data[i]);
    return value;
}

void u64ToBytes(quint64 value, char *out)
{
    for (int i = 7; i >= 0; --i) {
        out[i] = char(value & 0xFF);
        value >>= 8;
    }
}

quint64 desBlock(quint64 key, quint64 block)
{
    std::array<quint64, 16> subkeys{};
    const quint64 k56 = permute(key, 64, kPc1, 56);
    quint32 c = quint32((k56 >> 28) & 0xFFFFFFF);
    quint32 d = quint32(k56 & 0xFFFFFFF);
    for (int round = 0; round < 16; ++round) {
        for (int s = 0; s < kShifts[round]; ++s) {
            c = ((c << 1) | (c >> 27)) & 0xFFFFFFF;
            d = ((d << 1) | (d >> 27)) & 0xFFFFFFF;
        }
        subkeys[round] = permute((quint64(c) << 28) | d, 56, kPc2, 48);
    }
    const quint64 ip = permute(block, 64, kIp, 64);
    quint32 left = quint32(ip >> 32);
    quint32 right = quint32(ip & 0xFFFFFFFF);
    for (int round = 0; round < 16; ++round) {
        const quint64 expanded = permute(right, 32, kE, 48) ^ subkeys[round];
        quint32 sboxed = 0;
        for (int j = 0; j < 8; ++j) {
            const int six = int((expanded >> (42 - 6 * j)) & 0x3F);
            const int row = ((six & 0x20) >> 4) | (six & 1);
            const int col = (six >> 1) & 0xF;
            sboxed = (sboxed << 4) | kSbox[j][row * 16 + col];
        }
        const quint32 f = quint32(permute(sboxed, 32, kP, 32));
        const quint32 next = left ^ f;
        left = right;
        right = next;
    }
    return permute((quint64(right) << 32) | left, 64, kFp, 64);
}

int reverseBits(int value)
{
    int result = 0;
    for (int i = 0; i < 8; ++i)
        result |= ((value >> i) & 1) << (7 - i);
    return result;
}

QByteArray zlibCompress(const QByteArray &data)
{
    uLongf size = compressBound(uLong(data.size()));
    QByteArray out(int(size), Qt::Uninitialized);
    if (compress2(reinterpret_cast<Bytef *>(out.data()), &size, reinterpret_cast<const Bytef *>(data.constData()),
                  uLong(data.size()), Z_DEFAULT_COMPRESSION) != Z_OK)
        return {};
    out.resize(int(size));
    return out;
}

QHash<quint32, quint32> formatSizes(quint32 flags, const QByteArray &payload)
{
    QHash<quint32, quint32> sizes;
    int offset = 0;
    for (int bit = 0; bit < 16; ++bit) {
        if (!(flags & (1u << bit)))
            continue;
        if (offset + 4 > payload.size())
            break;
        sizes.insert(1u << bit, getU32(payload.constData() + offset));
        offset += 4;
    }
    return sizes;
}

} // namespace

// Поток zlib (Zlib и четыре потока Tight живут всё соединение).
class Inflater
{
public:
    Inflater()
    {
        std::memset(&m_stream, 0, sizeof m_stream);
        m_ok = inflateInit(&m_stream) == Z_OK;
    }
    ~Inflater()
    {
        if (m_ok)
            inflateEnd(&m_stream);
    }
    Inflater(const Inflater &) = delete;
    Inflater &operator=(const Inflater &) = delete;

    // Распаковать не больше limit байт. leftover - остались нераспакованные входные данные.
    bool run(const char *data, int size, int limit, QByteArray *out, bool *leftover)
    {
        if (!m_ok)
            return false;
        out->resize(limit);
        m_stream.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(data));
        m_stream.avail_in = uInt(size);
        m_stream.next_out = reinterpret_cast<Bytef *>(out->data());
        m_stream.avail_out = uInt(limit);
        bool ended = false;
        while (true) {
            const int ret = inflate(&m_stream, Z_SYNC_FLUSH);
            if (ret == Z_STREAM_END) {
                ended = true;
                break;
            }
            if (ret == Z_BUF_ERROR)
                break;  // нет продвижения: данных или места больше нет
            if (ret != Z_OK)
                return false;
            if (m_stream.avail_in == 0 || m_stream.avail_out == 0)
                break;
        }
        out->resize(limit - int(m_stream.avail_out));
        if (leftover)
            *leftover = !ended && m_stream.avail_in > 0;
        return true;
    }

private:
    z_stream m_stream;
    bool m_ok = false;
};

QString codecKey(Codec codec)
{
    switch (codec) {
    case Codec::Zlib:
        return QStringLiteral("zlib");
    case Codec::Raw:
        return QStringLiteral("raw");
    case Codec::Tight:
        break;
    }
    return QStringLiteral("tight");
}

std::optional<Codec> codecFromKey(const QString &key)
{
    if (key == QLatin1String("tight"))
        return Codec::Tight;
    if (key == QLatin1String("zlib"))
        return Codec::Zlib;
    if (key == QLatin1String("raw"))
        return Codec::Raw;
    return std::nullopt;
}

QByteArray PixelFormat::pack() const
{
    QByteArray out;
    putU8(out, bits);
    putU8(out, depth);
    putU8(out, 0);  // little-endian
    putU8(out, 1);  // true colour
    putU16(out, redMax);
    putU16(out, greenMax);
    putU16(out, blueMax);
    putU8(out, redShift);
    putU8(out, greenShift);
    putU8(out, blueShift);
    out.append(3, '\0');
    return out;
}

// --- Сообщения клиента ---------------------------------------------------------------------

namespace {

// Значения QVariant сообщений Veyon Server (QDataStream Qt_5_5: [u32 тип][u8 null][тело])
// с пределами самого сервера. Разбор ручной: QDataStream >> QVariant резервирует память по
// счётчику из потока, не ограничивает вложенность и создаёт любые типы, в том числе
// GUI-типы вне GUI-потока; мусор после рассинхронизации потока ронял бы программу.
class VeyonVariantReader
{
public:
    explicit VeyonVariantReader(const QByteArray &data) : m_data(data) {}

    bool atEnd() const { return m_pos >= m_data.size(); }

    bool read(QVariant *out, int depth = 0)
    {
        quint32 kind = 0;
        const char *flag = nullptr;
        if (depth > MaxDepth || !u32(&kind) || !take(1, &flag))
            return false;
        const char *p = nullptr;
        switch (kind) {
        case 1:  // bool
            if (!take(1, &p))
                return false;
            *out = QVariant(*p != 0);
            return true;
        case 2:  // int
            if (!take(4, &p))
                return false;
            *out = QVariant(qFromBigEndian<qint32>(p));
            return true;
        case 3:  // uint
            if (!take(4, &p))
                return false;
            *out = QVariant(qFromBigEndian<quint32>(p));
            return true;
        case 4:  // qlonglong
            if (!take(8, &p))
                return false;
            *out = QVariant(qFromBigEndian<qint64>(p));
            return true;
        case 5:  // qulonglong
            if (!take(8, &p))
                return false;
            *out = QVariant(qFromBigEndian<quint64>(p));
            return true;
        case 10: {  // QString
            QString text;
            if (!string(&text))
                return false;
            *out = text;
            return true;
        }
        case 12: {  // QByteArray
            quint32 size = 0;
            if (!u32(&size))
                return false;
            if (size == NullSize) {
                *out = QByteArray();
                return true;
            }
            if (!take(qsizetype(size), &p))
                return false;
            *out = QByteArray(p, qsizetype(size));
            return true;
        }
        case 19: {  // QRect: левая, верхняя, правая, нижняя
            if (!take(16, &p))
                return false;
            *out = QRect(QPoint(qFromBigEndian<qint32>(p), qFromBigEndian<qint32>(p + 4)),
                         QPoint(qFromBigEndian<qint32>(p + 8), qFromBigEndian<qint32>(p + 12)));
            return true;
        }
        case 30:  // QUuid: data1..data4 в порядке big-endian, как RFC 4122
            if (!take(16, &p))
                return false;
            *out = QUuid::fromRfc4122(QByteArrayView(p, 16));
            return true;
        case 11: {  // QStringList
            quint32 n = 0;
            if (!count(&n))
                return false;
            QStringList list;
            for (quint32 i = 0; i < n; ++i) {
                QString text;
                if (!string(&text))
                    return false;
                list.append(text);
            }
            *out = list;
            return true;
        }
        case 9: {  // QVariantList
            quint32 n = 0;
            if (!count(&n))
                return false;
            QVariantList list;
            for (quint32 i = 0; i < n; ++i) {
                QVariant item;
                if (!read(&item, depth + 1))
                    return false;
                list.append(item);
            }
            *out = list;
            return true;
        }
        case 8: {  // QVariantMap
            quint32 n = 0;
            if (!count(&n))
                return false;
            QVariantMap map;
            for (quint32 i = 0; i < n; ++i) {
                QString key;
                QVariant item;
                if (!string(&key) || !read(&item, depth + 1))
                    return false;
                map.insert(key, item);
            }
            *out = map;
            return true;
        }
        default:
            return false;
        }
    }

private:
    static constexpr quint32 NullSize = 0xFFFFFFFFu;
    static constexpr quint32 MaxStringBytes = 64 * 1024;
    static constexpr quint32 MaxContainer = 1024;
    static constexpr int MaxDepth = 3;

    bool take(qsizetype size, const char **ptr)
    {
        if (size < 0 || m_data.size() - m_pos < size)
            return false;
        *ptr = m_data.constData() + m_pos;
        m_pos += size;
        return true;
    }

    bool u32(quint32 *value)
    {
        const char *p = nullptr;
        if (!take(4, &p))
            return false;
        *value = qFromBigEndian<quint32>(p);
        return true;
    }

    bool count(quint32 *value) { return u32(value) && *value <= MaxContainer; }

    bool string(QString *out)
    {
        quint32 size = 0;
        if (!u32(&size))
            return false;
        if (size == NullSize) {
            *out = QString();
            return true;
        }
        const char *p = nullptr;
        if (size > MaxStringBytes || size % 2 || !take(qsizetype(size), &p))
            return false;
        QString text(qsizetype(size / 2), Qt::Uninitialized);
        for (qsizetype i = 0; i < text.size(); ++i)
            text[i] = QChar(qFromBigEndian<quint16>(p + 2 * i));
        *out = text;
        return true;
    }

    const QByteArray &m_data;
    qsizetype m_pos = 0;
};

} // namespace

std::optional<VeyonFeature> parseVeyonFeature(const QByteArray &payload)
{
    VeyonVariantReader reader(payload);
    QVariant uid;
    QVariant command;
    QVariant arguments;
    if (!reader.read(&uid) || !reader.read(&command))
        return std::nullopt;
    if (!reader.atEnd() && !reader.read(&arguments))
        return std::nullopt;
    if (uid.typeId() != QMetaType::QUuid)
        return std::nullopt;
    VeyonFeature feature;
    feature.uid = uid.toUuid().toString(QUuid::WithoutBraces);
    feature.command = command.toInt();
    feature.arguments = arguments.toMap();
    return feature;
}

QByteArray msgSetPixelFormat(const PixelFormat &format)
{
    return QByteArray(4, '\0') + format.pack();
}

QByteArray msgSetEncodings(const QList<qint32> &encodings)
{
    QByteArray out;
    putU8(out, 2);
    putU8(out, 0);
    putU16(out, int(encodings.size()));
    for (const qint32 value : encodings)
        putU32(out, quint32(value));
    return out;
}

QByteArray msgUpdateRequest(bool incremental, int x, int y, int width, int height)
{
    QByteArray out;
    putU8(out, 3);
    putU8(out, incremental ? 1 : 0);
    putU16(out, x);
    putU16(out, y);
    putU16(out, width);
    putU16(out, height);
    return out;
}

QByteArray msgSetDesktopSize(QSize size, quint32 screenId, quint32 flags)
{
    QByteArray out;
    putU8(out, 251);
    putU8(out, 0);
    putU16(out, size.width());
    putU16(out, size.height());
    putU8(out, 1);  // один экран Xvnc
    putU8(out, 0);
    putU32(out, screenId);
    putU32(out, 0);  // x, y
    putU16(out, size.width());
    putU16(out, size.height());
    putU32(out, flags);
    return out;
}

QByteArray msgServerScaling(int width, int height)
{
    QByteArray out;
    putU8(out, ThumbnailMessage);
    putU8(out, 0);
    putU16(out, qBound(0, width, 0xFFFF));
    putU16(out, qBound(0, height, 0xFFFF));
    return out;
}

QByteArray msgKey(quint32 keysym, bool down)
{
    QByteArray out;
    putU8(out, 4);
    putU8(out, down ? 1 : 0);
    out.append(2, '\0');
    putU32(out, keysym);
    return out;
}

QByteArray msgPointer(int mask, int x, int y)
{
    QByteArray out;
    putU8(out, 5);
    putU8(out, mask & 0xFF);
    putU16(out, qMax(0, x) & 0xFFFF);
    putU16(out, qMax(0, y) & 0xFFFF);
    return out;
}

QByteArray msgClientCutText(const QString &text)
{
    QString normalized = text;
    normalized.replace(QLatin1String("\r\n"), QLatin1String("\n"));
    bool latin = true;
    for (const QChar ch : normalized) {
        if (ch.unicode() > 0xFF) {
            latin = false;
            break;
        }
    }
    QByteArray data = latin ? normalized.toLatin1() : normalized.toUtf8();
    data.truncate(MaxTextBytes);
    QByteArray out;
    putU8(out, 6);
    out.append(3, '\0');
    putU32(out, quint32(data.size()));
    return out + data;
}

QByteArray msgExtClipboard(quint32 flags, const QByteArray &payload)
{
    QByteArray body;
    putU32(body, flags);
    body += payload;
    QByteArray out;
    putU8(out, 6);
    out.append(3, '\0');
    putU32(out, quint32(-qint32(body.size())));
    return out + body;
}

QByteArray msgFilesJson(const QByteArray &json)
{
    QByteArray out;
    putU8(out, FilesMessage);
    putU8(out, FilesJson);
    out.append(2, '\0');
    putU32(out, quint32(json.size()));
    return out + json;
}

QByteArray msgFilesData(quint32 transfer, const QByteArray &data)
{
    QByteArray out;
    putU8(out, FilesMessage);
    putU8(out, FilesData);
    out.append(2, '\0');
    putU32(out, quint32(data.size() + 4));
    putU32(out, transfer);
    return out + data;
}

QByteArray extClipboardCaps()
{
    QByteArray sizes;
    putU32(sizes, MaxClipboardBytes);
    return msgExtClipboard(CbCaps | CbText | CbRequest | CbPeek | CbNotify | CbProvide, sizes);
}

QByteArray extClipboardProvide(const QString &text)
{
    QString normalized = text;
    normalized.replace(QLatin1String("\r\n"), QLatin1String("\n"));
    normalized.replace(QLatin1Char('\n'), QLatin1String("\r\n"));
    QByteArray data = normalized.toUtf8();
    data.truncate(MaxClipboardBytes - 1);
    data.append('\0');
    QByteArray plain;
    putU32(plain, quint32(data.size()));
    plain += data;
    return msgExtClipboard(CbProvide | CbText, zlibCompress(plain));
}

QString decodeCutText(const QByteArray &data)
{
    QStringDecoder decoder(QStringDecoder::Utf8, QStringDecoder::Flag::Stateless);
    QString text = decoder.decode(data);
    if (decoder.hasError())
        text = QString::fromLatin1(data);
    text.replace(QLatin1String("\r\n"), QLatin1String("\n"));
    while (text.endsWith(QChar(0)))
        text.chop(1);
    return text;
}

std::optional<QString> parseExtProvide(quint32 flags, const QByteArray &payload)
{
    if (!(flags & CbText))
        return std::nullopt;
    Inflater inflater;
    QByteArray data;
    if (!inflater.run(payload.constData(), int(payload.size()), MaxClipboardBytes + 64, &data, nullptr))
        return std::nullopt;
    qint64 offset = 0;
    for (int bit = 0; bit < 16; ++bit) {
        const quint32 format = 1u << bit;
        if (!(flags & format))
            continue;
        if (offset + 4 > data.size())
            return std::nullopt;
        const quint32 size = getU32(data.constData() + offset);
        offset += 4;
        if (offset + qint64(size) > data.size())
            return std::nullopt;
        if (format == CbText) {
            QByteArray raw = data.mid(int(offset), int(size));
            const int zero = raw.indexOf('\0');
            if (zero >= 0)
                raw.truncate(zero);
            QString text = QString::fromUtf8(raw);
            text.replace(QLatin1String("\r\n"), QLatin1String("\n"));
            return text;
        }
        offset += size;
    }
    return std::nullopt;
}

QByteArray desEncryptBlock(const QByteArray &key, const QByteArray &block)
{
    QByteArray out(8, '\0');
    if (key.size() != 8 || block.size() != 8)
        return {};
    u64ToBytes(desBlock(bytesToU64(key.constData()), bytesToU64(block.constData())), out.data());
    return out;
}

QByteArray vncResponse(const QByteArray &challenge, const QString &password)
{
    if (challenge.size() != 16)
        return {};
    QByteArray encoded = password.toUtf8().left(8);
    encoded.append(8 - encoded.size(), '\0');
    QByteArray key(8, '\0');
    for (int i = 0; i < 8; ++i)
        key[i] = char(reverseBits(quint8(encoded.at(i))));
    return desEncryptBlock(key, challenge.left(8)) + desEncryptBlock(key, challenge.mid(8, 8));
}

QList<qint32> defaultEncodings(int compressLevel, bool cursorShape, Codec codec, int quality, bool serverScaling,
                               bool files)
{
    const int level = qBound(0, compressLevel, 9);
    const bool tight = codec == Codec::Tight;
    QList<qint32> encodings{EncCopyRect};
    if (tight)
        encodings << EncTight << EncZlib;
    else if (codec == Codec::Zlib)
        encodings << EncZlib;
    encodings << EncRaw << EncExtDesktopSize << EncDesktopSize;
    if (cursorShape)
        encodings << EncRichCursor << EncPointerPos;
    encodings << EncLastRect << EncExtClipboard << EncCompressLevel0 + level;
    if (tight && quality >= 0)
        encodings << EncQualityLevel0 + qBound(0, quality, 9);
    if (serverScaling)
        encodings << EncServerScaling;
    if (files)
        encodings << EncFiles;
    return encodings;
}

// --- Extended Clipboard ------------------------------------------------------------------

QList<QByteArray> ExtClipboardState::onMessage(quint32 flags, const QByteArray &payload, std::optional<QString> *text)
{
    QList<QByteArray> replies;
    *text = std::nullopt;
    if (flags & CbCaps) {
        enabled = true;
        serverFlags = flags;
        serverSizes = formatSizes(flags, payload);
        replies.append(extClipboardCaps());
        return replies;
    }
    if (!enabled)
        return replies;
    if ((flags & CbRequest) && (flags & CbText))
        replies.append(extClipboardProvide(localText));
    if (flags & CbPeek)
        replies.append(msgExtClipboard(CbNotify | (localText.isEmpty() ? 0 : CbText)));
    if ((flags & CbNotify) && (flags & CbText))
        replies.append(msgExtClipboard(CbRequest | CbText));
    if (flags & CbProvide)
        *text = parseExtProvide(flags, payload);
    return replies;
}

QList<QByteArray> ExtClipboardState::announce(const QString &text)
{
    localText = text;
    if (serverFlags & CbNotify)
        return {msgExtClipboard(CbNotify | CbText)};
    if (serverFlags & CbProvide) {
        // Предел сервера - для текста с CRLF и завершающим нулём (так он уходит в provide).
        const quint32 limit = serverSizes.value(CbText, 0);
        QString crlf = text;
        crlf.replace(QStringLiteral("\r\n"), QStringLiteral("\n")).replace(QLatin1Char('\n'), QStringLiteral("\r\n"));
        if (!limit || quint32(crlf.toUtf8().size()) + 1 <= limit)
            return {extClipboardProvide(text)};
    }
    return {};
}

// --- Вход ------------------------------------------------------------------------------------

RfbHandshake::RfbHandshake(const QString &password) : m_password(password) {}

RfbHandshake::Result RfbHandshake::fail(const QString &message, bool auth, bool passwordMissing)
{
    m_state = State::Failed;
    m_error = RfbError{message, auth, passwordMissing};
    return Result::Failed;
}

bool RfbHandshake::take(int size, QByteArray *out)
{
    if (m_buffer.size() < size)
        return false;
    *out = m_buffer.left(size);
    m_buffer.remove(0, size);
    return true;
}

QString RfbHandshake::reasonText(const QByteArray &raw) const
{
    // Текст чужой: только печатные символы и без лишней длины.
    return printable(QString::fromUtf8(raw)).trimmed().left(200);
}

QByteArray RfbHandshake::takeOutgoing()
{
    QByteArray out;
    out.swap(m_out);
    return out;
}

QByteArray RfbHandshake::takeLeftover()
{
    QByteArray out;
    out.swap(m_buffer);
    return out;
}

void RfbHandshake::afterSecurity()
{
    if (m_security == 2) {
        m_state = State::Challenge;
    } else if (m_version == 8) {
        m_state = State::SecurityResult;
    } else {
        m_out.append('\x01');  // общий доступ: не отключать других клиентов
        m_state = State::InitHead;
    }
}

RfbHandshake::Result RfbHandshake::feed(const QByteArray &data)
{
    m_buffer += data;
    QByteArray chunk;
    while (true) {
        switch (m_state) {
        case State::Banner: {
            if (!take(12, &chunk))
                return Result::NeedMore;
            const QByteArray digits = chunk.mid(8, 3);
            bool numeric = digits.size() == 3;
            for (const char ch : digits)
                numeric = numeric && ch >= '0' && ch <= '9';
            if (!chunk.startsWith("RFB 003.") || chunk.at(11) != '\n' || !numeric)
                return fail(QStringLiteral("Это не VNC-сервер (неизвестный ответ на порту)"));
            const int minor = digits.toInt();
            m_version = minor >= 8 ? 8 : minor >= 7 ? 7 : 3;
            m_out += QByteArrayLiteral("RFB 003.00") + QByteArray::number(m_version) + '\n';
            m_state = m_version == 3 ? State::SecurityV3 : State::SecurityCount;
            break;
        }
        case State::SecurityV3: {
            if (!take(4, &chunk))
                return Result::NeedMore;
            m_security = int(getU32(chunk.constData()));
            if (m_security == 0) {
                m_state = State::RefuseLength;
                break;
            }
            if (m_security != 1 && m_security != 2)
                return fail(QStringLiteral("Неподдерживаемый способ входа VNC (%1)").arg(m_security));
            if (m_security == 2 && m_password.isEmpty())
                return fail(QStringLiteral("Сервер VNC требует пароль"), true, true);
            afterSecurity();
            break;
        }
        case State::SecurityCount: {
            if (!take(1, &chunk))
                return Result::NeedMore;
            m_pending = quint8(chunk.at(0));
            m_state = m_pending ? State::SecurityTypes : State::RefuseLength;
            break;
        }
        case State::SecurityTypes: {
            if (!take(m_pending, &chunk))
                return Result::NeedMore;
            if (chunk.contains('\x01')) {
                m_security = 1;
            } else if (chunk.contains('\x02')) {
                m_security = 2;
            } else {
                QStringList names;
                for (const char value : chunk)
                    names << QString::number(quint8(value));
                return fail(QStringLiteral("Сервер VNC требует неподдерживаемый способ входа (типы %1)")
                                .arg(names.join(QStringLiteral(", "))));
            }
            if (m_security == 2 && m_password.isEmpty())
                return fail(QStringLiteral("Сервер VNC требует пароль"), true, true);
            m_out.append(char(m_security));
            afterSecurity();
            break;
        }
        case State::RefuseLength:
        case State::ResultLength: {
            if (!take(4, &chunk))
                return Result::NeedMore;
            const quint32 size = getU32(chunk.constData());
            if (size > quint32(MaxTextBytes))
                return fail(QStringLiteral("Сервер VNC прислал слишком длинное сообщение"));
            m_pending = int(size);
            m_state = m_state == State::RefuseLength ? State::RefuseText : State::ResultText;
            break;
        }
        case State::RefuseText: {
            if (!take(m_pending, &chunk))
                return Result::NeedMore;
            const QString reason = reasonText(chunk);
            return fail(QStringLiteral("Сервер VNC отказал: %1")
                            .arg(reason.isEmpty() ? QStringLiteral("без причины") : reason));
        }
        case State::Challenge: {
            if (!take(16, &chunk))
                return Result::NeedMore;
            m_out += vncResponse(chunk, m_password);
            m_state = State::SecurityResult;
            break;
        }
        case State::SecurityResult: {
            if (!take(4, &chunk))
                return Result::NeedMore;
            if (getU32(chunk.constData()) != 0) {
                if (m_version == 8) {
                    m_state = State::ResultLength;
                    break;
                }
                return fail(QStringLiteral("Неверный пароль VNC"), true);
            }
            m_out.append('\x01');
            m_state = State::InitHead;
            break;
        }
        case State::ResultText: {
            if (!take(m_pending, &chunk))
                return Result::NeedMore;
            const QString reason = reasonText(chunk);
            QString message = QStringLiteral("Неверный пароль VNC");
            if (!reason.isEmpty())
                message += QStringLiteral(" (%1)").arg(reason);
            return fail(message, true);
        }
        case State::InitHead: {
            if (m_buffer.size() < 24)
                return Result::NeedMore;
            const quint32 nameSize = getU32(m_buffer.constData() + 20);
            if (nameSize > quint32(MaxTextBytes))
                return fail(QStringLiteral("Сервер VNC прислал слишком длинное имя"));
            if (!take(24, &chunk))
                return Result::NeedMore;
            m_init.width = getU16(chunk.constData());
            m_init.height = getU16(chunk.constData() + 2);
            m_pending = int(nameSize);
            m_state = State::InitName;
            break;
        }
        case State::InitName: {
            if (!take(m_pending, &chunk))
                return Result::NeedMore;
            if (!m_init.width || !m_init.height || qint64(m_init.width) * m_init.height > MaxScreenPixels)
                return fail(QStringLiteral("Недопустимый размер экрана %1×%2").arg(m_init.width).arg(m_init.height));
            m_init.name = printable(QString::fromUtf8(chunk)).left(200);
            m_password.fill(QChar(0));
            m_password.clear();
            m_state = State::Done;
            return Result::Done;
        }
        case State::Done:
            return Result::Done;
        case State::Failed:
            return Result::Failed;
        }
    }
}

// --- Разбор потока сервера -------------------------------------------------------------------

RfbStreamParser::RfbStreamParser(int width, int height, const PixelFormat &format)
    : m_width(width), m_height(height), m_format(format), m_bpp(format.bytesPerPixel()),
      // TPIXEL Tight: 3 байта RGB только для 32 бит глубины 24 с 8 битами на канал.
      m_tpixel(format.bits == 32 && format.depth == 24 && format.redMax == 255 && format.greenMax == 255 &&
               format.blueMax == 255),
      m_zlib(std::make_unique<Inflater>())
{
}

RfbStreamParser::~RfbStreamParser() = default;

bool RfbStreamParser::fail(const QString &message)
{
    m_error = message;
    return false;
}

bool RfbStreamParser::resize(int width, int height)
{
    if (!width || !height || qint64(width) * height > MaxScreenPixels)
        return fail(QStringLiteral("Недопустимый размер экрана %1×%2").arg(width).arg(height));
    m_width = width;
    m_height = height;
    Event event;
    event.type = Event::Resize;
    event.width = width;
    event.height = height;
    emitEvent(std::move(event));
    return true;
}

bool RfbStreamParser::checkBounds(int x, int y, int w, int h)
{
    if (x + w > m_width || y + h > m_height)
        return fail(QStringLiteral("Сервер VNC прислал область за пределами экрана"));
    return true;
}

quint32 RfbStreamParser::rgb(const char *pixel) const
{
    if (m_tpixel)
        return (quint32(quint8(pixel[0])) << 16) | (quint32(quint8(pixel[1])) << 8) | quint8(pixel[2]);
    quint32 value = 0;
    for (int i = m_bpp - 1; i >= 0; --i)
        value = (value << 8) | quint8(pixel[i]);
    const quint32 r = ((value >> m_format.redShift) & quint32(m_format.redMax)) * 255 / quint32(m_format.redMax);
    const quint32 g = ((value >> m_format.greenShift) & quint32(m_format.greenMax)) * 255 / quint32(m_format.greenMax);
    const quint32 b = ((value >> m_format.blueShift) & quint32(m_format.blueMax)) * 255 / quint32(m_format.blueMax);
    return (r << 16) | (g << 8) | b;
}

void RfbStreamParser::finishUpdate()
{
    // Обновление только с подтверждением расширения kmsvnc пишется вне очереди:
    // на запрос клиента оно не отвечает.
    const bool infoOnly = m_infoRects && !m_pixelRects;
    m_infoRects = 0;
    m_pixelRects = 0;
    m_rectsLeft = 0;
    m_state = State::MessageType;
    if (!infoOnly) {
        Event event;
        event.type = Event::UpdateDone;
        emitEvent(std::move(event));
    }
}

bool RfbStreamParser::feed(const QByteArray &data, QList<Event> *events)
{
    m_events = events;
    m_buffer += data;
    bool ok = true;
    while (ok) {
        Step step = Step::Done;
        switch (m_state) {
        case State::MessageType:
            step = parseMessageType();
            break;
        case State::RectHeader: {
            if (m_rectsLeft <= 0) {
                finishUpdate();
                break;
            }
            Cursor c{m_buffer, m_pos};
            if (!c.has(12)) {
                step = Step::NeedMore;
                break;
            }
            m_rx = c.u16();
            m_ry = c.u16();
            m_rw = c.u16();
            m_rh = c.u16();
            m_encoding = qint32(c.u32());
            m_pos = c.pos;
            if (m_encoding == EncLastRect) {
                finishUpdate();
                break;
            }
            if (m_encoding == EncServerScaling) {
                // Подтверждение kmsvnc: x - версия, y - наибольший делитель.
                Event event;
                event.type = Event::ScalingInfo;
                event.version = m_rx;
                event.maxDivisor = m_ry;
                event.width = m_rw;
                event.height = m_rh;
                emitEvent(std::move(event));
                ++m_infoRects;
                if (--m_rectsLeft <= 0)
                    finishUpdate();
                break;
            }
            ++m_pixelRects;
            m_state = State::RectBody;
            break;
        }
        case State::RectBody:
            step = parseRect();
            if (step == Step::Done) {
                if (--m_rectsLeft <= 0)
                    finishUpdate();
                else
                    m_state = State::RectHeader;
            }
            break;
        case State::ColourMap:
        case State::Skip: {
            const qint64 available = qint64(m_buffer.size()) - m_pos;
            const qint64 part = qMin(available, m_skip);
            m_pos += int(part);
            m_skip -= part;
            if (m_skip > 0) {
                step = Step::NeedMore;
                break;
            }
            m_state = State::MessageType;
            break;
        }
        case State::CutText: {
            // m_skip - длина из заголовка: меньше 0 - Extended Clipboard.
            Cursor c{m_buffer, m_pos};
            if (m_skip < 0) {
                const int size = int(-m_skip);
                if (!c.has(size)) {
                    step = Step::NeedMore;
                    break;
                }
                Event event;
                event.type = Event::ExtClipboard;
                event.flags = c.u32();
                event.data = c.bytes(size - 4);
                m_pos = c.pos;
                emitEvent(std::move(event));
            } else {
                const int size = int(m_skip);
                if (!c.has(size)) {
                    step = Step::NeedMore;
                    break;
                }
                Event event;
                event.type = Event::ClipboardText;
                event.text = decodeCutText(c.bytes(size));
                m_pos = c.pos;
                emitEvent(std::move(event));
            }
            m_skip = 0;
            m_state = State::MessageType;
            break;
        }
        case State::Update:
            m_state = State::RectHeader;
            break;
        }
        if (step == Step::Failed)
            ok = false;
        else if (step == Step::NeedMore)
            break;
        else if (!m_error.isEmpty())
            ok = false;
    }
    if (m_pos > 0) {
        m_buffer.remove(0, m_pos);
        m_pos = 0;
    }
    m_events = nullptr;
    return ok && m_error.isEmpty();
}

RfbStreamParser::Step RfbStreamParser::parseMessageType()
{
    Cursor c{m_buffer, m_pos};
    if (!c.has(1))
        return Step::NeedMore;
    const int type = quint8(m_buffer.at(m_pos));
    switch (type) {
    case 0: {
        if (!c.has(4))
            return Step::NeedMore;
        c.u8();
        c.u8();
        m_rectsLeft = c.u16();
        m_pos = c.pos;
        m_pixelRects = 0;
        m_infoRects = 0;
        if (m_rectsLeft == 0)
            finishUpdate();
        else
            m_state = State::RectHeader;
        return Step::Done;
    }
    case 1: {  // SetColourMapEntries: true colour, пропускаем
        if (!c.has(6))
            return Step::NeedMore;
        c.u8();
        c.u8();
        c.u16();
        const int count = c.u16();
        m_pos = c.pos;
        m_skip = qint64(count) * 6;
        m_state = State::ColourMap;
        return Step::Done;
    }
    case 2: {
        m_pos = c.pos + 1;
        Event event;
        event.type = Event::Bell;
        emitEvent(std::move(event));
        return Step::Done;
    }
    case 3: {
        if (!c.has(8))
            return Step::NeedMore;
        c.u8();
        c.pos += 3;
        const qint32 length = qint32(c.u32());
        m_pos = c.pos;
        if (length < 0) {
            const qint64 size = -qint64(length);
            if (size < 4 || size > MaxClipboardBytes + 64) {
                fail(QStringLiteral("Недопустимое сообщение буфера обмена"));
                return Step::Failed;
            }
            m_skip = -size;
            m_state = State::CutText;
        } else if (length > MaxClipboardBytes) {
            m_skip = length;
            m_state = State::Skip;
        } else if (length) {
            m_skip = length;
            m_state = State::CutText;
        }
        return Step::Done;
    }
    case VeyonFeatureMessage: {
        // Veyon Server вставляет в поток свои сведения (пользователь, сеанс, мониторы).
        if (!c.has(5))
            return Step::NeedMore;
        c.u8();
        const quint32 length = c.u32();
        if (length > MaxVeyonMessageBytes) {
            fail(QStringLiteral("Недопустимое сообщение Veyon Server"));
            return Step::Failed;
        }
        if (length > MaxVeyonParsedBytes) {
            m_pos = c.pos;
            m_skip = length;
            m_state = State::Skip;
            return Step::Done;
        }
        if (!c.has(length))
            return Step::NeedMore;
        Event event;
        event.type = Event::VeyonMessage;
        event.data = c.bytes(int(length));
        m_pos = c.pos;
        emitEvent(std::move(event));
        return Step::Done;
    }
    case FilesMessage: {
        // Файлы через буфер обмена kmsvnc: сервер шлёт их только после EncFiles клиента.
        if (!c.has(8))
            return Step::NeedMore;
        c.u8();
        const int kind = c.u8();
        c.u16();
        const quint32 length = c.u32();
        if (length > MaxFilesMessageBytes || (kind == FilesData && length < 4)) {
            fail(QStringLiteral("Недопустимое сообщение о файлах"));
            return Step::Failed;
        }
        if (!c.has(length))
            return Step::NeedMore;
        Event event;
        if (kind == FilesJson) {
            event.type = Event::FilesJson;
            event.data = c.bytes(int(length));
        } else if (kind == FilesData) {
            event.type = Event::FilesData;
            event.flags = c.u32();
            event.data = c.bytes(int(length - 4));
        } else {
            c.pos += int(length);  // вид новее клиента
            m_pos = c.pos;
            return Step::Done;
        }
        m_pos = c.pos;
        emitEvent(std::move(event));
        return Step::Done;
    }
    default:
        fail(QStringLiteral("Неизвестное сообщение сервера VNC (%1)").arg(type));
        return Step::Failed;
    }
}

RfbStreamParser::Step RfbStreamParser::parseRect()
{
    const int x = m_rx, y = m_ry, w = m_rw, h = m_rh;
    Cursor c{m_buffer, m_pos};
    switch (m_encoding) {
    case EncTight:
        return parseTight();
    case EncRaw: {
        if (!w || !h)
            return Step::Done;
        if (!checkBounds(x, y, w, h))
            return Step::Failed;
        const qint64 size = qint64(w) * h * m_bpp;
        if (!c.has(size))
            return Step::NeedMore;
        Event event;
        event.type = Event::RawRect;
        event.x = x;
        event.y = y;
        event.width = w;
        event.height = h;
        event.data = c.bytes(int(size));
        m_pos = c.pos;
        emitEvent(std::move(event));
        return Step::Done;
    }
    case EncCopyRect: {
        if (!c.has(4))
            return Step::NeedMore;
        const int srcX = c.u16();
        const int srcY = c.u16();
        m_pos = c.pos;
        if (!w || !h)
            return Step::Done;
        if (!checkBounds(x, y, w, h) || !checkBounds(srcX, srcY, w, h))
            return Step::Failed;
        Event event;
        event.type = Event::CopyRect;
        event.x = x;
        event.y = y;
        event.width = w;
        event.height = h;
        event.srcX = srcX;
        event.srcY = srcY;
        emitEvent(std::move(event));
        return Step::Done;
    }
    case EncZlib: {
        if (!c.has(4))
            return Step::NeedMore;
        const quint32 length = c.u32();
        // Границы до распаковки: иначе размер области задаёт сервер.
        if (!checkBounds(x, y, w, h))
            return Step::Failed;
        const qint64 expected = qint64(w) * h * m_bpp;
        if (qint64(length) > expected + 65536 + 1024) {
            fail(QStringLiteral("Недопустимый размер сжатых данных"));
            return Step::Failed;
        }
        if (!c.has(length))
            return Step::NeedMore;
        const char *compressed = c.ptr();
        c.pos += int(length);
        m_pos = c.pos;
        if (!expected)
            return Step::Done;
        QByteArray data;
        bool leftover = false;
        if (!m_zlib->run(compressed, int(length), int(expected + 1), &data, &leftover) || data.size() != expected) {
            fail(QStringLiteral("Повреждённые сжатые данные VNC"));
            return Step::Failed;
        }
        Event event;
        event.type = Event::RawRect;
        event.x = x;
        event.y = y;
        event.width = w;
        event.height = h;
        event.data = std::move(data);
        emitEvent(std::move(event));
        return Step::Done;
    }
    case EncDesktopSize:
        return resize(w, h) ? Step::Done : Step::Failed;
    case EncExtDesktopSize: {
        if (!c.has(4))
            return Step::NeedMore;
        const int number = quint8(m_buffer.at(c.pos));
        if (number > MaxScreens) {
            fail(QStringLiteral("Слишком много мониторов в раскладке"));
            return Step::Failed;
        }
        if (!c.has(4 + 16 * number))
            return Step::NeedMore;
        c.pos += 4;
        Event event;
        event.type = Event::Screens;
        for (int i = 0; i < number; ++i) {
            const quint32 id = c.u32();
            const int sx = c.u16();
            const int sy = c.u16();
            const int sw = c.u16();
            const int sh = c.u16();
            const quint32 flags = c.u32();
            if (number == 1) {
                event.screenId = id;
                event.flags = flags;
            }
            event.screens.append(QRect(sx, sy, sw, sh));
        }
        m_pos = c.pos;
        if (y == 0) {  // статус 0: раскладка действует
            if (w != m_width || h != m_height) {
                if (!resize(w, h))
                    return Step::Failed;
            }
            emitEvent(std::move(event));
        }
        return Step::Done;
    }
    case EncRichCursor: {
        if (w > MaxCursorSide || h > MaxCursorSide) {
            fail(QStringLiteral("Слишком большой курсор"));
            return Step::Failed;
        }
        Event event;
        event.type = Event::CursorShape;
        event.x = x;
        event.y = y;
        event.width = w;
        event.height = h;
        if (w && h) {
            const int pixels = w * h * m_bpp;
            const int mask = ((w + 7) / 8) * h;
            if (!c.has(pixels + mask))
                return Step::NeedMore;
            event.data = c.bytes(pixels);
            event.mask = c.bytes(mask);
            m_pos = c.pos;
        }
        emitEvent(std::move(event));
        return Step::Done;
    }
    case EncPointerPos: {
        Event event;
        event.type = Event::PointerPos;
        event.x = x;
        event.y = y;
        emitEvent(std::move(event));
        return Step::Done;
    }
    default:
        fail(QStringLiteral("Сервер VNC прислал неподдерживаемое кодирование (%1)").arg(m_encoding));
        return Step::Failed;
    }
}

RfbStreamParser::Step RfbStreamParser::parseTight()
{
    const int x = m_rx, y = m_ry, w = m_rw, h = m_rh;
    if (!checkBounds(x, y, w, h))
        return Step::Failed;
    Cursor c{m_buffer, m_pos};
    if (!c.has(1))
        return Step::NeedMore;
    const int control = c.u8();
    // Компактная длина: 1-3 байта по 7 бит, третий байт целиком.
    auto compactLength = [&c, this](qint64 *value) -> Step {
        qint64 result = 0;
        for (const int shift : {0, 7, 14}) {
            if (!c.has(1))
                return Step::NeedMore;
            const int byte = c.u8();
            if (shift == 14) {
                result |= qint64(byte) << 14;
                break;
            }
            result |= qint64(byte & 0x7F) << shift;
            if (!(byte & 0x80))
                break;
        }
        if (result > MaxTightLength) {
            fail(QStringLiteral("Недопустимая длина данных Tight"));
            return Step::Failed;
        }
        *value = result;
        return Step::Done;
    };
    auto resetStreams = [this, control] {
        for (int stream = 0; stream < 4; ++stream) {
            if (control & (1 << stream))
                m_tight[stream].reset();
        }
    };
    const int subtype = control >> 4;
    if (subtype == TightFill) {
        const int size = tightPixelSize();
        if (!c.has(size))
            return Step::NeedMore;
        const quint32 color = rgb(c.ptr());
        c.pos += size;
        m_pos = c.pos;
        resetStreams();
        if (w && h) {
            Event event;
            event.type = Event::FillRect;
            event.x = x;
            event.y = y;
            event.width = w;
            event.height = h;
            event.color = color;
            emitEvent(std::move(event));
        }
        return Step::Done;
    }
    if (subtype == TightJpeg) {
        qint64 length = 0;
        const Step step = compactLength(&length);
        if (step != Step::Done)
            return step;
        if (length > qint64(w) * h * 4 + 65536) {
            fail(QStringLiteral("Недопустимый размер JPEG"));
            return Step::Failed;
        }
        if (!c.has(length))
            return Step::NeedMore;
        QByteArray data = c.bytes(int(length));
        m_pos = c.pos;
        resetStreams();
        if (w && h) {
            Event event;
            event.type = Event::JpegRect;
            event.x = x;
            event.y = y;
            event.width = w;
            event.height = h;
            event.data = std::move(data);
            emitEvent(std::move(event));
        }
        return Step::Done;
    }
    if (subtype & 0x08) {
        fail(QStringLiteral("Неподдерживаемый вид сжатия Tight (%1)").arg(subtype));
        return Step::Failed;
    }
    if (w > TightMaxWidth) {
        fail(QStringLiteral("Слишком широкая область Tight"));
        return Step::Failed;
    }
    const int stream = subtype & 0x03;
    const int pixelSize = tightPixelSize();
    int filter = TightFilterCopy;
    if (subtype & 0x04) {
        if (!c.has(1))
            return Step::NeedMore;
        filter = c.u8();
    }
    QList<quint32> colors;
    int bits = 8;
    qint64 rowBytes = 0;
    if (filter == TightFilterPalette) {
        if (!c.has(1))
            return Step::NeedMore;
        const int count = c.u8() + 1;
        if (!c.has(qint64(count) * pixelSize))
            return Step::NeedMore;
        for (int i = 0; i < count; ++i) {
            colors.append(rgb(c.ptr()));
            c.pos += pixelSize;
        }
        bits = count == 2 ? 1 : 8;
        rowBytes = bits == 1 ? (w + 7) / 8 : w;
    } else if (filter == TightFilterCopy || filter == TightFilterGradient) {
        rowBytes = qint64(w) * pixelSize;
    } else {
        fail(QStringLiteral("Неизвестный фильтр Tight (%1)").arg(filter));
        return Step::Failed;
    }
    const qint64 expected = rowBytes * h;
    QByteArray data;
    if (expected < TightMinToCompress) {
        if (!c.has(expected))
            return Step::NeedMore;
        data = c.bytes(int(expected));
        m_pos = c.pos;
        resetStreams();
    } else {
        qint64 length = 0;
        const Step step = compactLength(&length);
        if (step != Step::Done)
            return step;
        if (length > expected + expected / 100 + 1024) {
            fail(QStringLiteral("Недопустимый размер сжатых данных"));
            return Step::Failed;
        }
        if (!c.has(length))
            return Step::NeedMore;
        const char *compressed = c.ptr();
        c.pos += int(length);
        m_pos = c.pos;
        resetStreams();
        std::unique_ptr<Inflater> &inflater = m_tight[stream];
        if (!inflater)
            inflater = std::make_unique<Inflater>();
        bool leftover = false;
        if (!inflater->run(compressed, int(length), int(expected + 1), &data, &leftover) || data.size() != expected ||
            leftover) {
            fail(QStringLiteral("Повреждённые сжатые данные Tight"));
            return Step::Failed;
        }
    }
    if (!w || !h)
        return Step::Done;
    Event event;
    event.x = x;
    event.y = y;
    event.width = w;
    event.height = h;
    if (filter == TightFilterPalette) {
        event.type = Event::PaletteRect;
        event.bits = bits;
        event.data = std::move(data);
        event.colors = colors;
        emitEvent(std::move(event));
        return Step::Done;
    }
    if (filter == TightFilterGradient)
        data = ungradient(data, w, h);
    event.type = m_tpixel ? Event::RgbRect : Event::RawRect;
    event.data = std::move(data);
    emitEvent(std::move(event));
    return Step::Done;
}

QByteArray RfbStreamParser::ungradient(const QByteArray &data, int w, int h) const
{
    // Обратный градиентный фильтр Tight (серверы с JPEG его не шлют).
    if (m_tpixel) {
        QByteArray out = data;
        auto *o = reinterpret_cast<quint8 *>(out.data());
        const auto *d = reinterpret_cast<const quint8 *>(data.constData());
        const int stride = w * 3;
        for (int row = 0; row < h; ++row) {
            const int base = row * stride;
            for (int col = 0; col < w; ++col) {
                const int index = base + col * 3;
                for (int ch = 0; ch < 3; ++ch) {
                    const int left = col ? o[index - 3 + ch] : 0;
                    const int up = row ? o[index - stride + ch] : 0;
                    const int corner = (row && col) ? o[index - stride - 3 + ch] : 0;
                    const int predicted = qBound(0, left + up - corner, 255);
                    o[index + ch] = quint8((predicted + d[index + ch]) & 0xFF);
                }
            }
        }
        return out;
    }
    const int size = m_bpp;
    const int count = w * h;
    QList<quint32> values(count);
    for (int i = 0; i < count; ++i) {
        quint32 value = 0;
        for (int b = size - 1; b >= 0; --b)
            value = (value << 8) | quint8(data.at(i * size + b));
        values[i] = value;
    }
    const struct {
        int shift;
        quint32 maximum;
    } channels[3] = {{m_format.redShift, quint32(m_format.redMax)},
                     {m_format.greenShift, quint32(m_format.greenMax)},
                     {m_format.blueShift, quint32(m_format.blueMax)}};
    QList<quint32> result(count, 0);
    for (int row = 0; row < h; ++row) {
        for (int col = 0; col < w; ++col) {
            const int index = row * w + col;
            quint32 pixel = 0;
            for (const auto &channel : channels) {
                const qint64 left = col ? (result[index - 1] >> channel.shift) & channel.maximum : 0;
                const qint64 up = row ? (result[index - w] >> channel.shift) & channel.maximum : 0;
                const qint64 corner = (row && col) ? (result[index - w - 1] >> channel.shift) & channel.maximum : 0;
                const qint64 predicted = qBound<qint64>(0, left + up - corner, channel.maximum);
                const quint32 delta = (values[index] >> channel.shift) & channel.maximum;
                pixel |= ((quint32(predicted) + delta) & channel.maximum) << channel.shift;
            }
            result[index] = pixel;
        }
    }
    QByteArray out(count * size, '\0');
    for (int i = 0; i < count; ++i) {
        quint32 value = result[i];
        for (int b = 0; b < size; ++b) {
            out[i * size + b] = char(value & 0xFF);
            value >>= 8;
        }
    }
    return out;
}

} // namespace dno::vnc
