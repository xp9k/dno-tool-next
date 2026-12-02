#include "audio/xmmodule.h"

#include <QFile>

#include <algorithm>
#include <cmath>

namespace dno::xm {

namespace {

constexpr double Pi = 3.14159265358979323846;
constexpr int MaxChannels = 64;
constexpr int MaxPatterns = 256;
constexpr int MaxRows = 256;
constexpr int MaxInstruments = 128;
constexpr int MaxSamples = 16;
constexpr int XmVersion = 0x0104;
constexpr char Signature[] = "Extended Module: ";

// Половина синусоиды FastTracker 2 (вибрато, тремоло).
constexpr int VibTable[32] = {0,   24,  49,  74,  97,  120, 141, 161, 180, 197, 212, 224, 235, 244, 250, 253,
                              255, 253, 250, 244, 235, 224, 212, 197, 180, 161, 141, 120, 97,  74,  49,  24};

// Символы 0x80..0xFF кодовой страницы 437: так тексты модулей показывают трекеры.
constexpr char16_t Cp437High[128] = {0x00C7, 0x00FC, 0x00E9, 0x00E2, 0x00E4, 0x00E0, 0x00E5, 0x00E7, 0x00EA, 0x00EB, 0x00E8, 0x00EF, 0x00EE, 0x00EC, 0x00C4, 0x00C5, 0x00C9, 0x00E6, 0x00C6, 0x00F4, 0x00F6, 0x00F2, 0x00FB, 0x00F9, 0x00FF, 0x00D6, 0x00DC, 0x00A2, 0x00A3, 0x00A5, 0x20A7, 0x0192, 0x00E1, 0x00ED, 0x00F3, 0x00FA, 0x00F1, 0x00D1, 0x00AA, 0x00BA, 0x00BF, 0x2310, 0x00AC, 0x00BD, 0x00BC, 0x00A1, 0x00AB, 0x00BB, 0x2591, 0x2592, 0x2593, 0x2502, 0x2524, 0x2561, 0x2562, 0x2556, 0x2555, 0x2563, 0x2551, 0x2557, 0x255D, 0x255C, 0x255B, 0x2510, 0x2514, 0x2534, 0x252C, 0x251C, 0x2500, 0x253C, 0x255E, 0x255F, 0x255A, 0x2554, 0x2569, 0x2566, 0x2560, 0x2550, 0x256C, 0x2567, 0x2568, 0x2564, 0x2565, 0x2559, 0x2558, 0x2552, 0x2553, 0x256B, 0x256A, 0x2518, 0x250C, 0x2588, 0x2584, 0x258C, 0x2590, 0x2580, 0x03B1, 0x00DF, 0x0393, 0x03C0, 0x03A3, 0x03C3, 0x00B5, 0x03C4, 0x03A6, 0x0398, 0x03A9, 0x03B4, 0x221E, 0x03C6, 0x03B5, 0x2229, 0x2261, 0x00B1, 0x2265, 0x2264, 0x2320, 0x2321, 0x00F7, 0x2248, 0x00B0, 0x2219, 0x00B7, 0x221A, 0x207F, 0x00B2, 0x25A0, 0x00A0};

// Номера эффектов XM (буквенные идут после F).
constexpr int FxGlobalVolume = 16;  // G
constexpr int FxGlobalSlide = 17;   // H
constexpr int FxKeyOff = 20;        // K
constexpr int FxEnvelopePos = 21;   // L
constexpr int FxPanSlide = 25;      // P
constexpr int FxMultiRetrig = 27;   // R
constexpr int FxExtraFine = 33;     // X

// Изменение громкости при многократном перезапуске (Rxy), по значению x.
int retrigVolume(int kind, int v)
{
    switch (kind & 15) {
    case 1: return v - 1;
    case 2: return v - 2;
    case 3: return v - 4;
    case 4: return v - 8;
    case 5: return v - 16;
    case 6: return v * 2 / 3;
    case 7: return v / 2;
    case 9: return v + 1;
    case 10: return v + 2;
    case 11: return v + 4;
    case 12: return v + 8;
    case 13: return v + 16;
    case 14: return v * 3 / 2;
    case 15: return v * 2;
    default: return v;
    }
}

struct FormatError {
    QString message;
};

void need(const QByteArray &data, qint64 offset, qint64 size)
{
    if (offset < 0 || size < 0 || offset + size > data.size())
        throw FormatError{QStringLiteral("Файл модуля обрезан")};
}

quint8 u8(const QByteArray &data, qint64 at)
{
    return quint8(data.at(at));
}

int s8(const QByteArray &data, qint64 at)
{
    return qint8(data.at(at));
}

quint16 u16(const QByteArray &data, qint64 at)
{
    return quint16(u8(data, at) | (u8(data, at + 1) << 8));
}

quint32 u32(const QByteArray &data, qint64 at)
{
    return quint32(u16(data, at)) | (quint32(u16(data, at + 2)) << 16);
}

// Кусок файла [offset, offset + size), обрезанный по концу файла.
QByteArray slice(const QByteArray &data, qint64 offset, qint64 size)
{
    if (offset >= data.size() || size <= 0)
        return {};
    return data.mid(offset, std::min<qint64>(size, data.size() - offset));
}

QByteArray padded(QByteArray bytes, qint64 size)
{
    if (bytes.size() < size)
        bytes.append(QByteArray(size - bytes.size(), '\0'));
    return bytes;
}

// Текст поля: до нулевого байта, cp437, непечатаемые символы - пробелы, без пробелов по краям.
QString text(const QByteArray &raw)
{
    QString out;
    for (const char ch : raw) {
        const uchar b = uchar(ch);
        if (b == 0)
            break;
        if (b < 0x20 || b == 0x7F || b == 0xFF)
            out.append(QLatin1Char(' '));
        else if (b < 0x80)
            out.append(QLatin1Char(char(b)));
        else
            out.append(QChar(Cp437High[b - 0x80]));
    }
    return out.trimmed();
}

QByteArray unpackPattern(const QByteArray &raw, int rows, int channels)
{
    const int total = rows * channels;
    QByteArray cells(total * 5, '\0');
    int q = 0;
    const int size = int(raw.size());
    for (int index = 0; index < total; ++index) {
        if (q >= size)
            break;
        const int base = index * 5;
        const uchar head = uchar(raw.at(q++));
        if (head & 0x80) {
            for (int k = 0; k < 5; ++k) {
                if (head & (1 << k)) {
                    if (q >= size)
                        throw FormatError{QStringLiteral("Повреждён шаблон модуля")};
                    cells[base + k] = raw.at(q++);
                }
            }
        } else {
            if (q + 4 > size)
                throw FormatError{QStringLiteral("Повреждён шаблон модуля")};
            cells[base] = char(head);
            for (int k = 0; k < 4; ++k)
                cells[base + 1 + k] = raw.at(q + k);
            q += 4;
        }
    }
    return cells;
}

Envelope envelope(const QByteArray &header, int pointsAt, int count, int flags, int sustain, int loopStart, int loopEnd)
{
    count = std::min(count, 12);
    if (!(flags & 1) || count < 1)
        return {};
    Envelope env;
    env.enabled = true;
    int lastX = 0;
    for (int index = 0; index < count; ++index) {
        const int x = u16(header, pointsAt + index * 4);
        const int y = u16(header, pointsAt + index * 4 + 2);
        lastX = std::max(lastX, x);
        env.points.emplace_back(lastX, std::min(y, 64));
    }
    if ((flags & 2) && sustain < count)
        env.sustain = sustain;
    if ((flags & 4) && loopStart <= loopEnd && loopEnd < count) {
        env.loopStart = loopStart;
        env.loopEnd = loopEnd;
    }
    return env;
}

std::vector<float> decodeSample(const QByteArray &raw, bool sixteen)
{
    std::vector<float> pcm;
    if (sixteen) {
        const qsizetype count = raw.size() / 2;
        pcm.reserve(count);
        quint16 value = 0;
        for (qsizetype i = 0; i < count; ++i) {
            value = quint16(value + u16(raw, i * 2));
            pcm.push_back(float(qint16(value)) / 32768.0f);
        }
    } else {
        pcm.reserve(raw.size());
        quint8 value = 0;
        for (const char ch : raw) {
            value = quint8(value + quint8(ch));
            pcm.push_back(float(qint8(value)) / 128.0f);
        }
    }
    return pcm;
}

Sample buildSample(const QString &name, std::vector<float> pcm, qint64 loopStart, qint64 loopLength, int loopType,
                   int volume, int finetune, int panning, int relativeNote)
{
    const qint64 size = qint64(pcm.size());
    if (loopType == 0 || loopLength <= 0 || loopStart >= size) {
        loopStart = 0;
        loopLength = 0;
    } else {
        loopLength = std::min(loopLength, size - loopStart);
    }
    Sample sample;
    sample.name = name;
    float guard = 0.0f;
    if (loopLength) {
        const qint64 loopEnd = loopStart + loopLength;
        std::vector<float> body(pcm.begin(), pcm.begin() + loopEnd);
        if (loopType == 2) {
            for (qint64 i = loopEnd - 1; i >= loopStart; --i)
                body.push_back(pcm[i]);
            loopLength *= 2;
        }
        guard = body[loopStart];
        sample.data = std::move(body);
    } else {
        sample.data = std::move(pcm);
    }
    sample.length = int(sample.data.size());
    sample.data.push_back(guard);
    sample.loopStart = int(loopStart);
    sample.loopLength = int(loopLength);
    sample.volume = std::min(volume, 64);
    sample.finetune = finetune;
    sample.panning = panning;
    sample.relativeNote = relativeNote;
    return sample;
}

Module parseModule(const QByteArray &data)
{
    if (data.size() < 80 || !data.startsWith(Signature))
        throw FormatError{QStringLiteral("Это не модуль XM")};
    Module module;
    module.title = text(data.mid(17, 20));
    module.tracker = text(data.mid(38, 20));
    const int version = u16(data, 58);
    if (version != XmVersion)
        throw FormatError{QStringLiteral("Неподдерживаемая версия XM: 0x%1").arg(version, 4, 16, QLatin1Char('0'))};
    const quint32 headerSize = u32(data, 60);
    int songLength = u16(data, 64);
    const int restart = u16(data, 66);
    const int channels = u16(data, 68);
    const int patternCount = u16(data, 70);
    const int instrumentCount = u16(data, 72);
    const int flags = u16(data, 74);
    const int speed = u16(data, 76);
    const int bpm = u16(data, 78);
    if (channels < 1 || channels > MaxChannels)
        throw FormatError{QStringLiteral("Недопустимое число каналов: %1").arg(channels)};
    if (patternCount > MaxPatterns || instrumentCount > MaxInstruments)
        throw FormatError{QStringLiteral("Слишком много шаблонов или инструментов")};
    songLength = std::min(songLength, 256);
    if (songLength < 1)
        throw FormatError{QStringLiteral("Пустой порядок шаблонов")};
    need(data, 80, songLength);
    for (int i = 0; i < songLength; ++i)
        module.orders.push_back(u8(data, 80 + i));

    qint64 offset = 60 + qint64(headerSize);
    for (int p = 0; p < patternCount; ++p) {
        need(data, offset, 9);
        const quint32 packedHeader = u32(data, offset);
        const int rows = u16(data, offset + 5);
        const int packedSize = u16(data, offset + 7);
        const qint64 body = offset + packedHeader;
        need(data, body, packedSize);
        if (rows < 1 || rows > MaxRows)
            throw FormatError{QStringLiteral("Недопустимое число строк шаблона: %1").arg(rows)};
        Pattern pattern;
        pattern.rows = rows;
        pattern.cells = packedSize ? unpackPattern(data.mid(body, packedSize), rows, channels)
                                   : QByteArray(rows * channels * 5, '\0');
        module.patterns.push_back(std::move(pattern));
        offset = body + packedSize;
    }

    for (int n = 0; n < instrumentCount; ++n) {
        need(data, offset, 4);
        const quint32 instSize = u32(data, offset);
        if (instSize < 4)
            throw FormatError{QStringLiteral("Повреждён заголовок инструмента")};
        const QByteArray header = padded(slice(data, offset, instSize), std::max<qint64>(263, instSize));
        Instrument instrument;
        instrument.name = text(header.mid(4, 22));
        const int sampleCount = u16(header, 27);
        offset += instSize;
        if (sampleCount > MaxSamples)
            throw FormatError{QStringLiteral("Слишком много сэмплов в инструменте: %1").arg(sampleCount)};
        if (sampleCount == 0) {
            instrument.keymap = QByteArray(96, '\0');
            module.instruments.push_back(std::move(instrument));
            continue;
        }
        const quint32 sampleHeaderSize = u32(header, 29);
        instrument.keymap = header.mid(33, 96);
        instrument.volumeEnvelope = envelope(header, 129, u8(header, 225), u8(header, 233), u8(header, 227),
                                             u8(header, 228), u8(header, 229));
        instrument.panningEnvelope = envelope(header, 177, u8(header, 226), u8(header, 234), u8(header, 230),
                                              u8(header, 231), u8(header, 232));
        instrument.fadeout = u16(header, 239);
        instrument.vibratoType = u8(header, 235);
        instrument.vibratoSweep = u8(header, 236);
        instrument.vibratoDepth = u8(header, 237);
        instrument.vibratoRate = u8(header, 238);

        struct Head {
            quint32 length, loopStart, loopLength;
            int volume, finetune, type, panning, relative;
            QString name;
        };
        std::vector<Head> heads;
        for (int s = 0; s < sampleCount; ++s) {
            need(data, offset, std::min<qint64>(sampleHeaderSize, 40));
            const QByteArray sh = padded(slice(data, offset, sampleHeaderSize), 40);
            heads.push_back({u32(sh, 0), u32(sh, 4), u32(sh, 8), u8(sh, 12), s8(sh, 13), u8(sh, 14), u8(sh, 15),
                             s8(sh, 16), text(sh.mid(18, 22))});
            offset += sampleHeaderSize;
        }
        for (const Head &head : heads) {
            // Обрезанный конец файла не роняет разбор: недостающие данные - тишина.
            const QByteArray raw = slice(data, offset, head.length);
            offset += head.length;
            const bool sixteen = head.type & 0x10;
            const int unit = sixteen ? 2 : 1;
            instrument.samples.push_back(buildSample(head.name, decodeSample(raw, sixteen), head.loopStart / unit,
                                                     head.loopLength / unit, head.type & 3, head.volume, head.finetune,
                                                     head.panning, head.relative));
            module.sampleNames.append(head.name);
        }
        module.instruments.push_back(std::move(instrument));
    }
    module.linear = flags & 1;
    module.channels = channels;
    module.restart = restart;
    module.speed = std::max(1, std::min(speed ? speed : 6, 31));
    module.bpm = std::max(32, std::min(bpm ? bpm : 125, 255));
    return module;
}

// Значение формы волны вибрато/тремоло 0..255 для позиции 0..255.
int wave(int position, int kind)
{
    const int index = (position >> 2) & 31;
    kind &= 3;
    if (kind == 0)
        return VibTable[index];
    if (kind == 1) {
        const int value = index << 3;
        return (position & 0x80) ? 255 - value : value;
    }
    return 255;
}

// Добавить голос в out (frames стереокадров) с плавной сменой громкости.
// false - сэмпл без петли закончился, иначе в newPos новая позиция.
bool mixVoice(float *out, int frames, const Sample &sample, double pos, double step, double gl0, double gr0, double gl1,
              double gr1, double *newPos)
{
    if (sample.length <= 0 || step <= 0.0 || frames == 0)
        return false;
    double endPos = pos + step * frames;
    const bool looped = sample.loopLength > 0;
    const double start = sample.loopStart;
    const double loop = sample.loopLength;
    const double loopEnd = start + loop;
    bool wrap = false;
    bool ended = false;
    if (looped) {
        if (endPos >= loopEnd || pos >= loopEnd) {
            wrap = true;
            if (endPos >= loopEnd)
                endPos = start + std::fmod(endPos - start, loop);
        }
    } else {
        if (pos >= sample.length)
            return false;
        ended = endPos > sample.length;
    }
    const float l0 = float(gl0);
    const float r0 = float(gr0);
    const float dl = float(gl1 - gl0);
    const float dr = float(gr1 - gr0);
    const float *data = sample.data.data();
    for (int i = 0; i < frames; ++i) {
        double p = pos + step * double(i);
        if (looped) {
            if (wrap && p >= loopEnd)
                p = start + std::fmod(p - start, loop);
        } else if (p >= sample.length) {
            break;
        }
        int index = int(p);
        index = std::clamp(index, 0, sample.length - 1);
        const float frac = float(p - index);
        const float left = data[index];
        const float signal = left + (data[index + 1] - left) * frac;
        const float t = float(double(i) / frames);
        out[2 * i] += signal * (l0 + dl * t);
        out[2 * i + 1] += signal * (r0 + dr * t);
    }
    if (ended)
        return false;
    *newPos = endPos;
    return true;
}

} // namespace

double Envelope::value(int tick) const
{
    if (tick <= points.front().first)
        return points.front().second;
    for (std::size_t index = 1; index < points.size(); ++index) {
        const auto [x1, y1] = points[index];
        if (tick <= x1) {
            const auto [x0, y0] = points[index - 1];
            if (x1 == x0)
                return y1;
            return y0 + double(y1 - y0) * (tick - x0) / (x1 - x0);
        }
    }
    return points.back().second;
}

int Envelope::advance(int tick, bool keyOn) const
{
    if (keyOn && sustain >= 0 && tick == points[sustain].first)
        return tick;
    ++tick;
    if (loopStart >= 0 && tick >= points[loopEnd].first)
        tick = points[loopStart].first;
    return tick;
}

QStringList Module::credits() const
{
    QStringList result;
    QStringList seen;
    const auto add = [&](const QString &raw) {
        const QString line = raw.trimmed();
        QString key;
        for (const QChar ch : line.toLower()) {
            if (ch.isLetterOrNumber())
                key.append(ch);
        }
        if (key.isEmpty())
            return;
        for (const QString &other : seen) {
            if (other.contains(key) || key.contains(other))
                return;
        }
        seen.append(key);
        result.append(line);
    };
    add(title);
    for (const Instrument &instrument : instruments)
        add(instrument.name);
    for (const QString &name : sampleNames)
        add(name);
    add(tracker);
    return result;
}

std::optional<Module> parse(const QByteArray &data, QString *error)
{
    try {
        return parseModule(data);
    } catch (const FormatError &failure) {
        if (error)
            *error = failure.message;
        return std::nullopt;
    }
}

std::optional<Module> load(const QString &path, QString *error)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        if (error)
            *error = file.errorString();
        return std::nullopt;
    }
    return parse(file.readAll(), error);
}

// --- Рендерер ------------------------------------------------------------------------------

Renderer::Renderer(std::shared_ptr<const Module> module, int sampleRate, double amplification)
    : m_module(std::move(module)), m_sampleRate(std::max(8000, sampleRate)), m_amplification(amplification),
      m_channels(m_module->channels), m_speed(m_module->speed), m_bpm(m_module->bpm)
{
    m_emptyPattern.rows = 64;
    m_emptyPattern.cells = QByteArray(64 * m_module->channels * 5, '\0');
    m_pattern = &patternAt(0);
}

std::vector<float> Renderer::render(int frames)
{
    std::vector<float> out(std::size_t(std::max(0, frames)) * 2);
    render(out.data(), frames);
    return out;
}

void Renderer::render(float *out, int frames)
{
    frames = std::max(0, frames);
    const std::size_t needed = std::size_t(frames) * 2;
    while (m_pending.size() - m_pendingStart < needed)
        renderTick();
    const float amplification = float(m_amplification);
    for (std::size_t i = 0; i < needed; ++i)
        out[i] = std::clamp(m_pending[m_pendingStart + i] * amplification, -1.0f, 1.0f);
    m_pendingStart += needed;
    if (m_pendingStart >= 1 << 16) {
        m_pending.erase(m_pending.begin(), m_pending.begin() + qsizetype(m_pendingStart));
        m_pendingStart = 0;
    }
}

const Pattern &Renderer::patternAt(int order) const
{
    const int index = m_module->orders[std::size_t(order)];
    if (index < int(m_module->patterns.size()))
        return m_module->patterns[std::size_t(index)];
    return m_emptyPattern;
}

void Renderer::setOrder(int order)
{
    const int count = int(m_module->orders.size());
    if (order >= count) {
        ++m_loops;
        order = m_module->restart < count ? m_module->restart : 0;
    }
    m_order = order;
    m_pattern = &patternAt(order);
    for (Channel &channel : m_channels) {
        channel.loopRow = 0;
        channel.loopCount = 0;
    }
}

void Renderer::advanceRow()
{
    if (m_loopJump) {
        m_row = *m_loopJump;
    } else if (m_jumpOrder || m_breakRow) {
        const int order = m_jumpOrder ? *m_jumpOrder : m_order + 1;
        if (m_jumpOrder && order <= m_order)
            ++m_loops;  // переход назад: песня зациклена эффектом B
        setOrder(order);
        const int row = m_breakRow.value_or(0);
        m_row = row < m_pattern->rows ? row : 0;
    } else {
        ++m_row;
        if (m_row >= m_pattern->rows) {
            setOrder(m_order + 1);
            m_row = 0;
        }
    }
    m_jumpOrder.reset();
    m_breakRow.reset();
    m_loopJump.reset();
}

void Renderer::renderTick()
{
    for (Channel &channel : m_channels) {
        channel.outPeriod = channel.period;
        channel.outVolume = channel.volume;
    }
    if (m_tick == 0 && m_delayPass == 0) {
        readRow();
    } else {
        for (Channel &channel : m_channels)
            tickEffects(channel, m_tick);
    }

    m_frameCarry += m_sampleRate * 2.5 / m_bpm;
    const int frames = int(m_frameCarry);
    m_frameCarry -= frames;
    const std::size_t at = m_pending.size();
    m_pending.resize(at + std::size_t(frames) * 2, 0.0f);
    for (Channel &channel : m_channels)
        mixChannel(channel, m_pending.data() + at, frames);
    m_synthesized += frames;

    ++m_tick;
    if (m_tick >= m_speed) {
        m_tick = 0;
        if (m_patternDelay > 0) {
            --m_patternDelay;
            ++m_delayPass;
        } else {
            m_delayPass = 0;
            advanceRow();
        }
    }
}

void Renderer::readRow()
{
    const QByteArray &cells = m_pattern->cells;
    const int base = m_row * m_module->channels * 5;
    for (int index = 0; index < int(m_channels.size()); ++index) {
        Channel &channel = m_channels[std::size_t(index)];
        const int at = base + index * 5;
        const int note = quint8(cells.at(at));
        const int inst = quint8(cells.at(at + 1));
        const int vol = quint8(cells.at(at + 2));
        const int effect = quint8(cells.at(at + 3));
        const int param = quint8(cells.at(at + 4));
        channel.effect = effect;
        channel.param = param;
        channel.volcmd = vol;
        channel.delayed.reset();
        if (effect == 0xE && (param >> 4) == 0xD && (param & 15)) {
            channel.delayed = Delayed{note, inst, vol, effect, param};
            continue;
        }
        trigger(channel, note, inst, vol, effect, param);
        rowEffects(channel, vol, effect, param);
    }
}

double Renderer::notePeriod(int note, int finetune) const
{
    if (m_module->linear)
        return 7680.0 - note * 64.0 - finetune / 2.0;
    return 1712.0 * std::pow(2.0, (48 - note - finetune / 128.0) / 12.0);
}

double Renderer::frequency(double period) const
{
    period = std::max(1.0, period);
    if (m_module->linear)
        return 8363.0 * std::pow(2.0, (4608.0 - period) / 768.0);
    return 8363.0 * 1712.0 / period;
}

void Renderer::startFade(Channel &channel)
{
    if (channel.active && channel.sample && (channel.gainL != 0.0 || channel.gainR != 0.0)) {
        const double step = frequency(channel.outPeriod) / m_sampleRate;
        channel.fades.push_back({channel.sample, channel.pos, step, channel.gainL, channel.gainR});
    }
    channel.gainL = channel.gainR = 0.0;
}

void Renderer::restartSample(Channel &channel, int offset)
{
    startFade(channel);
    const Sample *sample = channel.sample;
    if (!sample || offset >= sample->length) {
        channel.active = false;
        return;
    }
    channel.pos = offset;
    channel.active = true;
}

void Renderer::keyOff(Channel &channel)
{
    channel.keyOn = false;
    if (!channel.instrument || !channel.instrument->volumeEnvelope.enabled) {
        channel.volume = 0;
        channel.outVolume = 0;
    }
}

void Renderer::trigger(Channel &channel, int note, int inst, int vol, int effect, int param)
{
    const bool porta = effect == 3 || effect == 5 || (vol >> 4) == 0xF;
    const auto &instruments = m_module->instruments;
    if (inst)
        channel.instrument = inst <= int(instruments.size()) ? &instruments[std::size_t(inst - 1)] : nullptr;
    if (note == NoteOff) {
        keyOff(channel);
        return;
    }
    if (effect == 9 && param)
        channel.memOffset = param;
    const Instrument *instrument = channel.instrument;
    if (note >= 1 && note <= 96 && instrument) {
        const int index = quint8(instrument->keymap.at(note - 1));
        const Sample *sample = index < int(instrument->samples.size()) ? &instrument->samples[std::size_t(index)] : nullptr;
        if (!sample) {
            if (!porta) {
                startFade(channel);
                channel.active = false;
            }
        } else {
            const int real = note - 1 + sample->relativeNote;
            if (real >= 0 && real < 119) {
                const double period = notePeriod(real, sample->finetune);
                if (porta && channel.active && channel.sample) {
                    channel.targetPeriod = period;
                } else {
                    channel.sample = sample;
                    channel.period = channel.outPeriod = period;
                    channel.targetPeriod = period;
                    const int offset = effect == 9 ? channel.memOffset * 256 : 0;
                    restartSample(channel, offset);
                    if (!(channel.vibWave & 4))
                        channel.vibPos = 0;
                    if (!(channel.tremWave & 4))
                        channel.tremPos = 0;
                    channel.retrigCount = 0;
                }
            }
        }
    }
    if (inst && instrument && channel.sample) {
        channel.volume = channel.outVolume = channel.sample->volume;
        channel.panning = channel.sample->panning;
        channel.keyOn = true;
        channel.fadeVolume = 32768;
        channel.volEnvTick = 0;
        channel.panEnvTick = 0;
        channel.autovibPos = 0;
        channel.autovibTicks = 0;
    }
}

void Renderer::rowEffects(Channel &channel, int vol, int effect, int param)
{
    const int command = vol >> 4;
    const int value = vol & 15;
    if (vol >= 0x10 && vol <= 0x50)
        channel.volume = channel.outVolume = vol - 0x10;
    else if (command == 0x8)
        channel.volume = channel.outVolume = std::max(0, channel.volume - value);
    else if (command == 0x9)
        channel.volume = channel.outVolume = std::min(64, channel.volume + value);
    else if (command == 0xA)
        channel.vibSpeed = value * 4;
    else if (command == 0xB && value)
        channel.vibDepth = value;
    else if (command == 0xC)
        channel.panning = value * 16;
    else if (command == 0xF && value)
        channel.portaSpeed = value * 64;

    const int hi = param >> 4;
    const int lo = param & 15;
    if (effect == 1 && param) {
        channel.memPortaUp = param;
    } else if (effect == 2 && param) {
        channel.memPortaDown = param;
    } else if (effect == 3 && param) {
        channel.portaSpeed = param * 4;
    } else if (effect == 4) {
        if (hi)
            channel.vibSpeed = hi * 4;
        if (lo)
            channel.vibDepth = lo;
    } else if ((effect == 5 || effect == 6 || effect == 0xA) && param) {
        channel.memVolSlide = param;
    } else if (effect == 7) {
        if (hi)
            channel.tremSpeed = hi * 4;
        if (lo)
            channel.tremDepth = lo;
    } else if (effect == 8) {
        channel.panning = param;
    } else if (effect == 0xB) {
        m_jumpOrder = param;
        if (!m_breakRow)
            m_breakRow = 0;
    } else if (effect == 0xC) {
        channel.volume = channel.outVolume = std::min(param, 64);
    } else if (effect == 0xD) {
        m_breakRow = hi * 10 + lo;
    } else if (effect == 0xE) {
        extendedRowEffect(channel, hi, lo);
    } else if (effect == 0xF && param) {
        if (param < 32)
            m_speed = param;
        else
            m_bpm = param;
    } else if (effect == FxGlobalVolume) {
        m_globalVolume = std::min(param, 64);
    } else if (effect == FxGlobalSlide && param) {
        channel.memGlobalSlide = param;
    } else if (effect == FxKeyOff && param == 0) {
        keyOff(channel);
    } else if (effect == FxEnvelopePos) {
        channel.volEnvTick = param;
        channel.panEnvTick = param;
    } else if (effect == FxPanSlide && param) {
        channel.memPanSlide = param;
    } else if (effect == FxMultiRetrig) {
        if (hi || lo) {
            const int old = channel.memRetrig;
            channel.memRetrig = ((hi ? hi : old >> 4) << 4) | (lo ? lo : old & 15);
        }
    } else if (effect == FxExtraFine) {
        if (hi == 1) {
            if (lo)
                channel.memXfineUp = lo;
            channel.period = channel.outPeriod = std::max(1.0, channel.period - channel.memXfineUp);
        } else if (hi == 2) {
            if (lo)
                channel.memXfineDown = lo;
            channel.period = channel.outPeriod = std::min(32000.0, channel.period + channel.memXfineDown);
        }
    }
}

void Renderer::extendedRowEffect(Channel &channel, int hi, int lo)
{
    if (hi == 1) {
        if (lo)
            channel.memFineUp = lo;
        channel.period = channel.outPeriod = std::max(1.0, channel.period - channel.memFineUp * 4);
    } else if (hi == 2) {
        if (lo)
            channel.memFineDown = lo;
        channel.period = channel.outPeriod = std::min(32000.0, channel.period + channel.memFineDown * 4);
    } else if (hi == 4) {
        channel.vibWave = lo;
    } else if (hi == 6) {
        if (lo == 0) {
            channel.loopRow = m_row;
        } else if (channel.loopCount == 0) {
            channel.loopCount = lo;
            m_loopJump = channel.loopRow;
        } else {
            --channel.loopCount;
            if (channel.loopCount)
                m_loopJump = channel.loopRow;
        }
    } else if (hi == 7) {
        channel.tremWave = lo;
    } else if (hi == 0xA) {
        if (lo)
            channel.memFineVolUp = lo;
        channel.volume = channel.outVolume = std::min(64, channel.volume + channel.memFineVolUp);
    } else if (hi == 0xB) {
        if (lo)
            channel.memFineVolDown = lo;
        channel.volume = channel.outVolume = std::max(0, channel.volume - channel.memFineVolDown);
    } else if (hi == 0xC && lo == 0) {
        channel.volume = channel.outVolume = 0;
    } else if (hi == 0xE && m_delayPass == 0 && m_patternDelay == 0) {
        m_patternDelay = lo;
    }
}

void Renderer::volumeSlide(Channel &channel)
{
    const int param = channel.memVolSlide;
    if (param >> 4)
        channel.volume = std::min(64, channel.volume + (param >> 4));
    else
        channel.volume = std::max(0, channel.volume - (param & 15));
    channel.outVolume = channel.volume;
}

void Renderer::tonePorta(Channel &channel)
{
    const double target = channel.targetPeriod;
    if (channel.period < target)
        channel.period = std::min(target, channel.period + channel.portaSpeed);
    else if (channel.period > target)
        channel.period = std::max(target, channel.period - channel.portaSpeed);
    channel.outPeriod = channel.period;
}

void Renderer::vibrato(Channel &channel)
{
    int delta = (wave(channel.vibPos, channel.vibWave) * channel.vibDepth) >> 5;
    if (channel.vibPos & 0x80)
        delta = -delta;
    channel.outPeriod = channel.period + delta;
    channel.vibPos = (channel.vibPos + channel.vibSpeed) & 255;
}

void Renderer::tickEffects(Channel &channel, int tick)
{
    if (channel.delayed) {
        const Delayed d = *channel.delayed;
        if (tick == (d.param & 15)) {
            channel.delayed.reset();
            trigger(channel, d.note, d.inst, d.vol, d.effect, d.param);
            rowEffects(channel, d.vol, d.effect, d.param);
        }
        return;
    }

    const int vol = channel.volcmd;
    const int command = vol >> 4;
    const int value = vol & 15;
    if (command == 0x6)
        channel.volume = channel.outVolume = std::max(0, channel.volume - value);
    else if (command == 0x7)
        channel.volume = channel.outVolume = std::min(64, channel.volume + value);
    else if (command == 0xB)
        vibrato(channel);
    else if (command == 0xD)
        channel.panning = std::max(0, channel.panning - value);
    else if (command == 0xE)
        channel.panning = std::min(255, channel.panning + value);
    else if (command == 0xF)
        tonePorta(channel);

    const int effect = channel.effect;
    const int param = channel.param;
    const int hi = param >> 4;
    const int lo = param & 15;
    if (effect == 0 && param) {
        // Порядок FastTracker 2: счётчик тиков идёт вниз от скорости.
        const int phase = (m_speed - tick % m_speed) % 3;
        if (phase) {
            const int shift = phase == 1 ? hi : lo;
            if (m_module->linear)
                channel.outPeriod = channel.period - shift * 64;
            else
                channel.outPeriod = channel.period * std::pow(2.0, -shift / 12.0);
        }
    } else if (effect == 1) {
        channel.period = channel.outPeriod = std::max(1.0, channel.period - channel.memPortaUp * 4);
    } else if (effect == 2) {
        channel.period = channel.outPeriod = std::min(32000.0, channel.period + channel.memPortaDown * 4);
    } else if (effect == 3) {
        tonePorta(channel);
    } else if (effect == 4) {
        vibrato(channel);
    } else if (effect == 5) {
        tonePorta(channel);
        volumeSlide(channel);
    } else if (effect == 6) {
        vibrato(channel);
        volumeSlide(channel);
    } else if (effect == 7) {
        int delta = (wave(channel.tremPos, channel.tremWave) * channel.tremDepth) >> 6;
        if (channel.tremPos & 0x80)
            delta = -delta;
        channel.outVolume = std::max(0, std::min(64, channel.volume + delta));
        channel.tremPos = (channel.tremPos + channel.tremSpeed) & 255;
    } else if (effect == 0xA) {
        volumeSlide(channel);
    } else if (effect == 0xE) {
        if (hi == 9 && lo && tick % lo == 0)
            restartSample(channel);
        else if (hi == 0xC && tick == lo)
            channel.volume = channel.outVolume = 0;
    } else if (effect == FxGlobalSlide) {
        const int slide = channel.memGlobalSlide;
        if (slide >> 4)
            m_globalVolume = std::min(64, m_globalVolume + (slide >> 4));
        else
            m_globalVolume = std::max(0, m_globalVolume - (slide & 15));
    } else if (effect == FxKeyOff && tick == param) {
        keyOff(channel);
    } else if (effect == FxPanSlide) {
        const int slide = channel.memPanSlide;
        if (slide >> 4)
            channel.panning = std::min(255, channel.panning + (slide >> 4));
        else
            channel.panning = std::max(0, channel.panning - (slide & 15));
    } else if (effect == FxMultiRetrig) {
        const int interval = channel.memRetrig & 15;
        if (interval) {
            ++channel.retrigCount;
            if (channel.retrigCount >= interval) {
                channel.retrigCount = 0;
                channel.volume = channel.outVolume =
                    std::max(0, std::min(64, retrigVolume(channel.memRetrig >> 4, channel.volume)));
                restartSample(channel);
            }
        }
    }
}

void Renderer::mixChannel(Channel &channel, float *out, int frames)
{
    if (!channel.fades.empty()) {
        const int span = std::min(frames, FadeFrames);
        double ignored = 0.0;
        for (const Fade &fade : channel.fades)
            mixVoice(out, span, *fade.sample, fade.pos, fade.step, fade.gainL, fade.gainR, 0.0, 0.0, &ignored);
        channel.fades.clear();
    }

    const Instrument *instrument = channel.instrument;
    double envelopeVolume = 1.0;
    double panning = channel.panning;
    double period = channel.outPeriod;
    if (instrument) {
        const Envelope &volumeEnv = instrument->volumeEnvelope;
        if (volumeEnv.enabled) {
            envelopeVolume = volumeEnv.value(channel.volEnvTick) / 64.0;
            channel.volEnvTick = volumeEnv.advance(channel.volEnvTick, channel.keyOn);
        }
        if (!channel.keyOn)
            channel.fadeVolume = std::max(0, channel.fadeVolume - instrument->fadeout);
        const Envelope &panEnv = instrument->panningEnvelope;
        if (panEnv.enabled) {
            const double swing = panEnv.value(channel.panEnvTick) - 32.0;
            panning = panning + swing * (128 - std::abs(panning - 128)) / 32.0;
            channel.panEnvTick = panEnv.advance(channel.panEnvTick, channel.keyOn);
        }
        if (instrument->vibratoDepth && instrument->vibratoRate)
            period += autoVibrato(channel, *instrument);
    }

    if (!channel.active || !channel.sample)
        return;
    const double level = channel.outVolume / 64.0 * envelopeVolume * channel.fadeVolume / 32768.0 * m_globalVolume / 64.0;
    panning = std::max(0.0, std::min(255.0, panning));
    const double targetL = level * std::sqrt((256.0 - panning) / 256.0);
    const double targetR = level * std::sqrt(panning / 256.0);
    const double step = frequency(period) / m_sampleRate;
    double position = 0.0;
    if (!mixVoice(out, frames, *channel.sample, channel.pos, step, channel.gainL, channel.gainR, targetL, targetR,
                  &position)) {
        channel.active = false;
        channel.gainL = channel.gainR = 0.0;
    } else {
        channel.pos = position;
        channel.gainL = targetL;
        channel.gainR = targetR;
    }
}

double Renderer::autoVibrato(Channel &channel, const Instrument &instrument)
{
    double depth = instrument.vibratoDepth;
    if (instrument.vibratoSweep && channel.keyOn)
        depth *= std::min(1.0, double(channel.autovibTicks) / instrument.vibratoSweep);
    ++channel.autovibTicks;
    const double phase = channel.autovibPos / 256.0;
    double value;
    switch (instrument.vibratoType & 3) {
    case 0: value = std::sin(2.0 * Pi * phase); break;
    case 1: value = phase < 0.5 ? 1.0 : -1.0; break;
    case 2: value = 1.0 - 2.0 * phase; break;
    default: value = 2.0 * phase - 1.0; break;
    }
    channel.autovibPos = (channel.autovibPos + instrument.vibratoRate) & 255;
    return value * depth;
}

} // namespace dno::xm
