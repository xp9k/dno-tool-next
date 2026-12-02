#include "ui/cameras/camerapreview.h"
#include "ui/cameras/decoderprobe.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QElapsedTimer>
#include <QMediaPlayer>
#include <QMutexLocker>
#include <QTimer>
#include <QUrl>
#include <QVideoFrame>
#include <QVideoSink>

#include <QHash>
#include <QMutex>

#include <algorithm>
#include <optional>

namespace dno {

namespace {

qint64 monotonicMs()
{
    static QElapsedTimer clock = [] {
        QElapsedTimer timer;
        timer.start();
        return timer;
    }();
    return clock.elapsed();
}

} // namespace

namespace {

bool hasNvidia()
{
#ifdef Q_OS_LINUX
    static const bool nvidia = [] {
        const QDir drm(QStringLiteral("/sys/class/drm"));
        for (const QString &card : drm.entryList({QStringLiteral("card*")}, QDir::Dirs | QDir::NoDotAndDotDot)) {
            QFile vendor(drm.filePath(card) + QStringLiteral("/device/vendor"));
            if (vendor.open(QIODevice::ReadOnly) && vendor.readAll().trimmed().toLower() == "0x10de")
                return true;
        }
        return false;
    }();
    return nvidia;
#else
    return false;
#endif
}

QString &activeDecoding()
{
    static QString value = QStringLiteral("gpu");
    return value;
}

} // namespace

QList<PreviewDecoder> previewDecoders()
{
    QList<PreviewDecoder> list;
    // Поля доступности заполняет probePreviewDecoders().
    const auto add = [&list](const QString &value, const QString &title, const QString &hint) {
        PreviewDecoder decoder;
        decoder.value = value;
        decoder.title = title;
        decoder.hint = hint;
        list.append(decoder);
    };
#if defined(Q_OS_LINUX)
    add(QStringLiteral("gpu"), QStringLiteral("Авто"),
        hasNvidia() ? QStringLiteral("Видеокарта NVIDIA: NVDEC (CUDA).")
                    : QStringLiteral("VA-API видеокарты, если драйвер его поддерживает, иначе процессор."));
    add(QStringLiteral("vaapi"), QStringLiteral("VA-API"),
        hasNvidia() ? QStringLiteral("Видеокарты Intel и AMD. На NVIDIA - через nvidia-vaapi-driver: кадр "
                                     "остаётся в видеокарте, но при выводе изображением драйвер ронял программу.")
                    : QStringLiteral("Видеокарты Intel и AMD (драйвер Mesa или intel-media-driver)."));
    if (hasNvidia())
        add(QStringLiteral("cuda"), QStringLiteral("NVDEC (CUDA)"),
            QStringLiteral("Декодер видеокарты NVIDIA."));
#elif defined(Q_OS_WIN)
    add(QStringLiteral("gpu"), QStringLiteral("Авто"), QStringLiteral("Direct3D 11 видеокарты."));
    add(QStringLiteral("d3d11va"), QStringLiteral("D3D11VA"), QStringLiteral("Direct3D 11: кадр остаётся в видеокарте."));
#else
    add(QStringLiteral("gpu"), QStringLiteral("Авто"), QStringLiteral("Декодер видеокарты, если он есть, иначе процессор."));
#endif
    add(QStringLiteral("cpu"), QStringLiteral("Программное"), QStringLiteral("Только процессор."));
    return list;
}

QList<PreviewDecoder> probePreviewDecoders()
{
    static QMutex lock;
    static std::optional<QList<PreviewDecoder>> cached;
    QMutexLocker locker(&lock);
    if (cached)
        return *cached;
    QList<PreviewDecoder> list = previewDecoders();
    QHash<QString, DecoderProbe> probes;
    for (PreviewDecoder &decoder : list) {
        if (decoder.value == QLatin1String("gpu") || decoder.value == QLatin1String("cpu"))
            continue;
        const DecoderProbe probe = probePreviewDecoder(decoder.value);
        probes.insert(decoder.value, probe);
        decoder.available = probe.available;
        decoder.reason = probe.reason;
    }
    // «Авто»: что выберется на самом деле (NVIDIA - CUDA, иначе устройство платформы, при отказе - процессор).
    const QString automatic = hasNvidia() ? QStringLiteral("cuda")
#ifdef Q_OS_WIN
                                          : QStringLiteral("d3d11va");
#else
                                          : QStringLiteral("vaapi");
#endif
    for (PreviewDecoder &decoder : list) {
        if (decoder.value != QLatin1String("gpu"))
            continue;
        if (!probes.contains(automatic))
            continue;  // проверять нечего: пояснение варианта говорит само за себя
        QString title = automatic;
        for (const PreviewDecoder &other : std::as_const(list)) {
            if (other.value == automatic)
                title = other.title;
        }
        const DecoderProbe probe = probes.value(automatic);
        decoder.reason = probe.available ? (probe.reason.isEmpty() ? title : QStringLiteral("%1, %2").arg(title, probe.reason))
                                         : QStringLiteral("процессор (%1: %2)").arg(title, probe.reason);
    }
    cached = list;
    return list;
}

QByteArray previewDeviceTypes(const QString &decoding)
{
    if (decoding == QLatin1String("cpu"))
        return QByteArray(",");
    if (decoding != QLatin1String("gpu"))
        return decoding.toLatin1();
    static const QByteArray adminValue = qgetenv("QT_FFMPEG_DECODING_HW_DEVICE_TYPES");
    if (!adminValue.isEmpty())
        return adminValue;
    if (hasNvidia() && qEnvironmentVariableIntValue("DNO_CAMERA_HW_DECODING") != 1)
        return QByteArray("cuda");
    return {};
}

void preparePreviewDecoding(const QString &decoding)
{
    QString value = QStringLiteral("gpu");
    for (const PreviewDecoder &decoder : previewDecoders()) {
        if (decoder.value == decoding)
            value = decoding;
    }
    activeDecoding() = value;
    const QByteArray types = previewDeviceTypes(value);
    if (!types.isEmpty())
        qputenv("QT_FFMPEG_DECODING_HW_DEVICE_TYPES", types);
}

QString activePreviewDecoding()
{
    return activeDecoding();
}

void preparePreviewEnvironment(const QString &transport)
{
    const QByteArray wanted = transport.toLatin1();
    if (qgetenv("QT_FFMPEG_RTSP_TRANSPORT") != wanted)
        qputenv("QT_FFMPEG_RTSP_TRANSPORT", wanted);
}

CameraStream::CameraStream(const QString &iid, const QString &url, QObject *parent)
    : QObject(parent), m_iid(iid), m_url(url), m_state(QStringLiteral("Подключение…"))
{
    m_player = new QMediaPlayer(this);
    m_sink = new QVideoSink(this);
    m_player->setVideoSink(m_sink);
    m_retry = new QTimer(this);
    m_retry->setSingleShot(true);
    connect(m_retry, &QTimer::timeout, this, &CameraStream::connectSource);
    m_watchdog = new QTimer(this);
    m_watchdog->setInterval(1000);
    connect(m_watchdog, &QTimer::timeout, this, &CameraStream::watch);
    // Прямое соединение: обработчик идёт в потоке декодера, GUI-поток кадры не преобразует.
    connect(m_sink, &QVideoSink::videoFrameChanged, this, &CameraStream::frame, Qt::DirectConnection);
    // Звука в просмотре нет, но по умолчанию Qt принимает и декодирует первую звуковую дорожку:
    // у шести камер со звуком это лишняя работа в каждом потоке. Запись идёт в ядре и не затрагивается.
    connect(m_player, &QMediaPlayer::tracksChanged, this, [this] {
        if (m_player->activeAudioTrack() != -1)
            m_player->setActiveAudioTrack(-1);
    });
    // Текст ошибки может содержать адрес с паролем: показывается общий статус.
    connect(m_player, &QMediaPlayer::errorOccurred, this, [this] { scheduleRetry(); });
    connect(m_player, &QMediaPlayer::mediaStatusChanged, this, [this](QMediaPlayer::MediaStatus status) {
        if (status == QMediaPlayer::EndOfMedia || status == QMediaPlayer::InvalidMedia)
            scheduleRetry();
    });
}

CameraStream::~CameraStream()
{
    stop();
}

void CameraStream::setPresentation(QSize size, int fps)
{
    QMutexLocker lock(&m_lock);
    if (fps != m_fps)
        m_nextFrameMs = 0;
    m_size = size.isValid() && !size.isEmpty() ? size : QSize(1920, 1080);
    m_fps = std::clamp(fps, 1, 25);
}

void CameraStream::setOutputRhi(QRhi *rhi)
{
    if (m_sink->rhi() != rhi)
        m_sink->setRhi(rhi);
}

void CameraStream::start(const QString &transport)
{
    m_transport = transport;
    preparePreviewEnvironment(transport);
    cameraGpuOutputAvailable();  // проверка вывода в GUI-потоке до первого кадра
    m_watchdog->start();
    connectSource();
}

void CameraStream::connectSource()
{
    QString state;
    {
        QMutexLocker lock(&m_lock);
        if (m_stopped)
            return;
        m_received = 0;
        m_nextFrameMs = 0;
        m_activityMs = monotonicMs();
        m_ready = {};
        m_state = QStringLiteral("Подключение…");
        state = m_state;
    }
    emit updated(m_iid, CameraPicture(), QSize(), 0, state);
    m_player->setSource(QUrl(m_url));
    m_player->play();
}

void CameraStream::frame(const QVideoFrame &videoFrame)
{
    if (!videoFrame.isValid())
        return;
    QSize target;
    {
        QMutexLocker lock(&m_lock);
        if (m_stopped)
            return;
        const qint64 now = monotonicMs();
        m_activityMs = now;
        m_received = QDateTime::currentMSecsSinceEpoch() / 1000.0;
        m_delay = 1;
        // Прореживание до заданной частоты: фаза сохраняется, долг после зависания не копится.
        const qint64 interval = 1000 / m_fps;
        if (m_nextFrameMs && now < m_nextFrameMs)
            return;
        m_nextFrameMs = m_nextFrameMs && now - m_nextFrameMs < interval ? m_nextFrameMs + interval : now + interval;
        target = m_size;
        ++m_active;
    }
    // Без вывода Qt Quick здесь преобразование и масштабирование: без блокировки.
    const CameraPicture picture = cameraPicture(videoFrame, target, cameraGpuOutputAvailable());
    const QSize source = videoFrame.size();
    bool post = false;
    {
        QMutexLocker lock(&m_lock);
        if (!m_stopped && !picture.isNull()) {
            m_state = QStringLiteral("Прямой эфир");
            m_ready = {picture, source, m_received, m_state, true};
            if (!m_delivering) {
                m_delivering = true;
                post = true;
            }
        }
        if (--m_active == 0)
            m_idle.wakeAll();
    }
    // Один запрос на поток: пока GUI не забрал кадр, следующие кадры заменяют его.
    if (post)
        QMetaObject::invokeMethod(this, &CameraStream::deliver, Qt::QueuedConnection);
}

void CameraStream::deliver()
{
    Ready ready;
    {
        QMutexLocker lock(&m_lock);
        m_delivering = false;
        if (m_stopped || !m_ready.valid)
            return;
        ready = std::move(m_ready);
        m_ready = {};
    }
    emit updated(m_iid, ready.picture, ready.source, ready.received, ready.state);
}

void CameraStream::scheduleRetry()
{
    int delay;
    QString state;
    double received;
    {
        QMutexLocker lock(&m_lock);
        if (m_stopped || m_retry->isActive())
            return;
        delay = m_delay;
        m_state = QStringLiteral("Нет потока • повтор через %1 с").arg(delay);
        m_delay = std::min(m_delay * 2, 15);
        m_ready = {};
        state = m_state;
        received = m_received;
    }
    m_retry->start(delay * 1000);
    m_player->stop();
    m_player->setSource(QUrl());
    emit updated(m_iid, CameraPicture(), QSize(), received, state);
}

void CameraStream::watch()
{
    if (m_retry->isActive())
        return;
    qint64 idle;
    double received;
    QString state;
    {
        QMutexLocker lock(&m_lock);
        idle = monotonicMs() - m_activityMs;
        received = m_received;
        state = m_state;
    }
    if (idle > 20000) {
        scheduleRetry();
    } else if (received > 0) {
        // Время без кадров растёт и при неподвижном потоке: подпись обновляется раз в секунду.
        emit updated(m_iid, CameraPicture(), QSize(), received, state);
    }
}

void CameraStream::stop()
{
    {
        QMutexLocker lock(&m_lock);
        if (m_stopped)
            return;
        m_stopped = true;
        // Обработчик кадра может идти в потоке декодера: после stop() объект можно удалять.
        while (m_active > 0)
            m_idle.wait(&m_lock);
        m_ready = {};
    }
    m_retry->stop();
    m_watchdog->stop();
    disconnect(m_sink, nullptr, this, nullptr);
    m_player->stop();
    m_player->setSource(QUrl());
}

void CameraPreviewController::setCameras(const QHash<QString, Target> &targets, const QString &transport, int fps)
{
    const bool restart = transport != m_transport;
    // До открытия источников: Qt читает транспорт при открытии.
    preparePreviewEnvironment(transport);
    m_transport = transport;
    for (auto it = m_streams.begin(); it != m_streams.end();) {
        const auto target = targets.find(it.key());
        if (restart || target == targets.end() || target->url != it.value()->url()) {
            it.value()->stop();
            it.value()->deleteLater();
            it = m_streams.erase(it);
        } else {
            it.value()->setPresentation(target->size, fps);
            ++it;
        }
    }
    for (auto it = targets.begin(); it != targets.end(); ++it) {
        if (m_streams.contains(it.key()) || m_streams.size() >= 16 || it->url.isEmpty())
            continue;
        auto *stream = new CameraStream(it.key(), it->url, this);
        connect(stream, &CameraStream::updated, this, &CameraPreviewController::updated);
        stream->setPresentation(it->size, fps);
        stream->setOutputRhi(m_rhi);
        m_streams.insert(it.key(), stream);
        stream->start(transport);
    }
}

void CameraPreviewController::setOutputRhi(QRhi *rhi)
{
    if (rhi == m_rhi)
        return;
    m_rhi = rhi;
    for (CameraStream *stream : std::as_const(m_streams))
        stream->setOutputRhi(rhi);
}

void CameraPreviewController::stop()
{
    for (CameraStream *stream : std::as_const(m_streams)) {
        stream->stop();
        stream->deleteLater();
    }
    m_streams.clear();
}

} // namespace dno
