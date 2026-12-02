#include "ui/about/moduleplayer.h"

#include <QAudioDevice>
#include <QAudioSink>
#include <QDir>
#include <QFileInfo>
#include <QLoggingCategory>
#include <QMediaDevices>

#include <algorithm>
#include <cmath>
#include <cstring>

#ifdef Q_OS_UNIX
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace dno {

namespace {

Q_LOGGING_CATEGORY(lcMusic, "dno.music")

constexpr double BufferSec = 0.25;
constexpr int FeedIntervalMs = 20;
constexpr int LevelBlock = 1024;
// Шкала уровня по RMS блока при усилении рендерера 0.35: у модуля окна медиана около 0.3,
// 95-й процентиль 0.45, тишина в паузах ниже 0.08.
constexpr double LevelFloor = 0.08;
constexpr double LevelRange = 0.45;

} // namespace

void allowRootPulseAccess()
{
#ifdef Q_OS_UNIX
    if (geteuid() != 0 || qEnvironmentVariableIsSet("PULSE_SERVER"))
        return;
    const QByteArray runtime = qgetenv("XDG_RUNTIME_DIR");
    if (runtime.isEmpty())
        return;
    struct stat info {};
    if (::stat(runtime.constData(), &info) != 0 || info.st_uid == 0)
        return;
    const QString socket = QDir(QString::fromLocal8Bit(runtime)).filePath(QStringLiteral("pulse/native"));
    if (QFileInfo::exists(socket)) {
        qputenv("PULSE_SERVER", (QStringLiteral("unix:") + socket).toLocal8Bit());
        qCInfo(lcMusic) << "Музыка: root использует звуковой сервер" << socket;
    }
#endif
}

ModuleMusicPlayer::ModuleMusicPlayer(std::shared_ptr<const xm::Module> module, QObject *parent, double volume)
    : QObject(parent), m_module(std::move(module)), m_volume(volume)
{
    m_timer.setTimerType(Qt::PreciseTimer);
    m_timer.setInterval(FeedIntervalMs);
    connect(&m_timer, &QTimer::timeout, this, &ModuleMusicPlayer::feed);
}

ModuleMusicPlayer::~ModuleMusicPlayer()
{
    stop();
}

bool ModuleMusicPlayer::start()
{
    if (isPlaying())
        return true;
    if (m_failed || !ensureSink())
        return false;
    m_io = m_sink->start();
    if (!m_io) {
        qCWarning(lcMusic) << "Музыка: не удалось открыть вывод";
        m_failed = true;
        return false;
    }
    m_written = 0;
    m_levels.clear();
    feed();
    m_timer.start();
    return true;
}

void ModuleMusicPlayer::stop()
{
    m_timer.stop();
    if (m_sink)
        m_sink->stop();
    m_io = nullptr;
    m_levels.clear();
    m_level = 0.0;
}

double ModuleMusicPlayer::level()
{
    if (!isPlaying() || !m_sink)
        return 0.0;
    const qint64 played = m_sink->processedUSecs() * m_rate / 1000000;
    while (!m_levels.empty() && m_levels.front().first <= played) {
        m_level = m_levels.front().second;
        m_levels.pop_front();
    }
    return m_level;
}

bool ModuleMusicPlayer::ensureSink()
{
    if (m_sink)
        return true;
    allowRootPulseAccess();
    const QAudioDevice device = QMediaDevices::defaultAudioOutput();
    if (device.isNull()) {
        qCWarning(lcMusic) << "Музыка: нет устройства вывода звука";
        m_failed = true;
        return false;
    }
    QAudioFormat format;
    format.setSampleRate(44100);
    format.setChannelCount(2);
    format.setSampleFormat(QAudioFormat::Int16);
    if (!device.isFormatSupported(format))
        format = device.preferredFormat();
    int bytes = 0;
    switch (format.sampleFormat()) {
    case QAudioFormat::Int16: bytes = 2; break;
    case QAudioFormat::Int32:
    case QAudioFormat::Float: bytes = 4; break;
    default: break;
    }
    if (bytes == 0 || format.channelCount() < 1 || format.sampleRate() < 8000) {
        qCWarning(lcMusic) << "Музыка: неподдерживаемый формат вывода" << format.sampleFormat() << format.channelCount()
                           << format.sampleRate();
        m_failed = true;
        return false;
    }
    m_format = format.sampleFormat();
    m_channels = format.channelCount();
    m_rate = format.sampleRate();
    m_frameBytes = bytes * m_channels;
    m_renderer = std::make_unique<xm::Renderer>(m_module, m_rate);
    m_sink = new QAudioSink(device, format, this);
    m_sink->setBufferSize(qsizetype(m_rate * BufferSec) * m_frameBytes);
    m_sink->setVolume(m_volume);
    return true;
}

QByteArray ModuleMusicPlayer::encode(const std::vector<float> &audio, int frames) const
{
    QByteArray out(qsizetype(frames) * m_frameBytes, '\0');
    char *data = out.data();
    for (int i = 0; i < frames; ++i) {
        const float left = audio[std::size_t(i) * 2];
        const float right = audio[std::size_t(i) * 2 + 1];
        for (int c = 0; c < m_channels; ++c) {
            float value = 0.0f;
            if (m_channels == 1)
                value = (left + right) * 0.5f;
            else if (c < 2)
                value = c == 0 ? left : right;
            if (m_format == QAudioFormat::Float) {
                std::memcpy(data, &value, 4);
                data += 4;
            } else if (m_format == QAudioFormat::Int32) {
                const qint32 sample = qint32(double(value) * 2147483520.0);
                std::memcpy(data, &sample, 4);
                data += 4;
            } else {
                const qint16 sample = qint16(value * 32767.0f);
                std::memcpy(data, &sample, 2);
                data += 2;
            }
        }
    }
    return out;
}

void ModuleMusicPlayer::rememberLevels(const std::vector<float> &audio, int frames)
{
    for (int start = 0; start < frames; start += LevelBlock) {
        const int count = std::min(LevelBlock, frames - start);
        double sum = 0.0;
        for (int i = start * 2; i < (start + count) * 2; ++i)
            sum += double(audio[std::size_t(i)]) * audio[std::size_t(i)];
        const double rms = std::sqrt(sum / (count * 2));
        m_levels.emplace_back(m_written + start + count, std::clamp((rms - LevelFloor) / LevelRange, 0.0, 1.0));
    }
    m_written += frames;
}

void ModuleMusicPlayer::feed()
{
    if (!m_io || !m_sink || !m_renderer)
        return;
    int frames = int(m_sink->bytesFree() / m_frameBytes);
    frames = std::min(frames, int(m_rate * BufferSec));
    if (frames < 64)
        return;
    const std::vector<float> audio = m_renderer->render(frames);
    rememberLevels(audio, frames);
    m_io->write(encode(audio, frames));
}

} // namespace dno
