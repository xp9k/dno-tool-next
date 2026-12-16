#include "vnc/vncworker.h"

#include <QColor>
#include <QCoreApplication>
#include <QImageReader>
#include <QMutexLocker>
#include <QPainter>
#include <QTcpSocket>
#include <QThread>
#include <QWebSocket>
#include <QTimer>

#include <cmath>
#include <cstring>

namespace dno::vnc {

namespace {

constexpr int ConnectTimeoutMs = 8000;
constexpr int HandshakeTimeoutMs = 15000;
// Туннель ядра: вход начинается после рукопожатия ядра с сервером (соединение до 5 с,
// подтверждение доступа на хосте Veyon до 15 с).
constexpr int TunnelHandshakeTimeoutMs = 25000;
constexpr int StatsIntervalMs = 1000;

QMutex &threadsLock()
{
    static QMutex mutex;
    return mutex;
}

QList<QPointer<QThread>> &activeThreads()
{
    static QList<QPointer<QThread>> threads;
    return threads;
}

// Таблица цветов QImage; индексы за пределами палитры сервера - чёрные.
QList<QRgb> colorTable(const QList<quint32> &colors, int size)
{
    QList<QRgb> table;
    table.reserve(size);
    for (int i = 0; i < size; ++i)
        table.append(i < colors.size() ? QRgb(0xFF000000u | colors.at(i)) : QRgb(0xFF000000u));
    return table;
}

} // namespace

const QList<int> &fpsLimits()
{
    static const QList<int> limits{0, 30, 15, 5};
    return limits;
}

bool validScale(int scale)
{
    return scale == ScaleAuto || (scale >= 1 && scale <= MaxScaleDivisor);
}

int scaleDivisor(int scale, int fullWidth)
{
    if (scale == ScaleAuto)
        return qMax(1, int(std::ceil(double(fullWidth) / AutoScaleWidth)));
    return validScale(scale) ? scale : 1;
}

bool jpegSupported()
{
    static const bool supported = [] {
        const QList<QByteArray> formats = QImageReader::supportedImageFormats();
        return formats.contains("jpeg") || formats.contains("jpg");
    }();
    return supported;
}

VncViewerWorker::VncViewerWorker(const Options &options)
    : m_host(options.host), m_port(options.port), m_tunnel(options.tunnel), m_password(options.password),
      m_pixelFormat(options.lowColor ? PixelFormat16 : PixelFormat32),
      m_imageFormat(options.lowColor ? QImage::Format_RGB16 : QImage::Format_RGB32), m_cursorShape(options.cursorShape),
      m_quality(options.quality), m_jpeg(jpegSupported()), m_codec(options.codec),
      m_scale(validScale(options.scale) ? options.scale : ScaleAuto), m_maxFps(qMax(0, options.maxFps))
{
}

VncViewerWorker::~VncViewerWorker() = default;

void VncViewerWorker::start()
{
    m_thread = new QThread;
    m_thread->setObjectName(QStringLiteral("vnc-viewer"));
    moveToThread(m_thread);
    connect(m_thread, &QThread::started, this, &VncViewerWorker::run);
    // Сам объект удаляется в GUI-потоке, когда его поток уже завершён: окно держит на него
    // QPointer и рисует кадр под его блокировкой. Удаление в потоке соединения (обрыв,
    // отказ сервера) оставляло окну висячий указатель: отрисовка ждала мьютекс в
    // освобождённой памяти, и вся программа висла или падала.
    // finished приходит раньше, чем поток удалит свои объекты (сокет, таймеры): GUI-поток
    // сначала дожидается полного завершения потока, иначе они удалялись бы дважды.
    connect(m_thread, &QThread::finished, QCoreApplication::instance(), [this, thread = QPointer<QThread>(m_thread)] {
        if (thread)
            thread->wait();
        delete this;
    });
    connect(m_thread, &QThread::finished, m_thread, &QObject::deleteLater);
    {
        QMutexLocker locker(&threadsLock());
        QList<QPointer<QThread>> &threads = activeThreads();
        threads.removeIf([](const QPointer<QThread> &thread) { return thread.isNull(); });
        threads.append(m_thread);
    }
    m_thread->start();
}

void VncViewerWorker::stop()
{
    m_stopped.store(true);
    QMetaObject::invokeMethod(this, [this] { shutdown(); }, Qt::QueuedConnection);
}

void VncViewerWorker::waitForAll(int msecs)
{
    QList<QPointer<QThread>> threads;
    {
        QMutexLocker locker(&threadsLock());
        threads = activeThreads();
    }
    QElapsedTimer timer;
    timer.start();
    for (const QPointer<QThread> &thread : threads) {
        if (thread)
            thread->wait(QDeadlineTimer(qMax<qint64>(0, msecs - timer.elapsed())));
    }
}

QSize VncViewerWorker::frameSize()
{
    QMutexLocker locker(&m_lock);
    return m_image.size();
}

// --- Очередь из GUI-потока -----------------------------------------------------------------

void VncViewerWorker::enqueue(OutItem item)
{
    bool post = false;
    {
        QMutexLocker locker(&m_outLock);
        m_out.append(std::move(item));
        if (!m_flushPosted) {
            m_flushPosted = true;
            post = true;
        }
    }
    if (post)
        QMetaObject::invokeMethod(this, [this] { flushQueue(); }, Qt::QueuedConnection);
}

void VncViewerWorker::sendKey(quint32 keysym, bool down)
{
    enqueue({Kind::Raw, msgKey(keysym, down), {}, 0});
}

void VncViewerWorker::sendPointer(int mask, int x, int y)
{
    QByteArray data = msgPointer(mask, x, y);
    bool post = false;
    {
        QMutexLocker locker(&m_outLock);
        if (!m_out.isEmpty() && m_out.last().kind == Kind::Raw && m_out.last().value == 1 &&
            m_out.last().data.at(1) == data.at(1)) {
            m_out.last().data = data;
        } else {
            m_out.append({Kind::Raw, data, {}, 1});
        }
        if (!m_flushPosted) {
            m_flushPosted = true;
            post = true;
        }
    }
    if (post)
        QMetaObject::invokeMethod(this, [this] { flushQueue(); }, Qt::QueuedConnection);
}

void VncViewerWorker::sendClipboard(const QString &text)
{
    enqueue({Kind::Clipboard, {}, text, 0});
}

void VncViewerWorker::pushFiles(int id, const QStringList &paths)
{
    OutItem item{Kind::PushFiles, {}, {}, id};
    item.paths = paths;
    enqueue(std::move(item));
}

void VncViewerWorker::fetchFiles(int id, quint32 offer)
{
    OutItem item{Kind::FetchFiles, {}, {}, id};
    item.offer = offer;
    enqueue(std::move(item));
}

void VncViewerWorker::cancelTransfer(int id)
{
    enqueue({Kind::CancelTransfer, {}, {}, id});
}

void VncViewerWorker::setCursorShape(bool enabled)
{
    enqueue({Kind::CursorShape, {}, {}, enabled ? 1 : 0});
}

void VncViewerWorker::setQuality(int quality)
{
    enqueue({Kind::Quality, {}, {}, quality});
}

void VncViewerWorker::setCodec(Codec codec)
{
    enqueue({Kind::Codec, {}, {}, int(codec)});
}

void VncViewerWorker::setScale(int scale)
{
    if (validScale(scale))
        enqueue({Kind::Scale, {}, {}, scale});
}

void VncViewerWorker::setRecoverySize(QSize size)
{
    enqueue({Kind::DesktopSize, {}, {}, 0, size});
}

void VncViewerWorker::setMaxFps(int fps)
{
    enqueue({Kind::Fps, {}, {}, qMax(0, fps)});
}

void VncViewerWorker::requestFullUpdate()
{
    enqueue({Kind::Full, {}, {}, 0});
}

QList<qint32> VncViewerWorker::encodings() const
{
    return defaultEncodings(6, m_cursorShape, m_codec, m_jpeg ? m_quality : -1, true, true);
}

// --- Поток соединения -------------------------------------------------------------------

void VncViewerWorker::run()
{
    m_clock.start();
    m_files.send = [this](const QByteArray &data) { write(data); };
    m_files.progress = [this](const TransferStatus &status) { emit transferChanged(status); };
    m_files.offered = [this](const FilesOffer &offer) { emit filesOffered(offer); };
    m_files.availability = [this](bool available, const QString &user) { emit filesAvailable(available, user); };
    m_connectTimer = new QTimer(this);
    m_connectTimer->setSingleShot(true);
    m_handshakeTimer = new QTimer(this);
    m_handshakeTimer->setSingleShot(true);
    m_requestTimer = new QTimer(this);
    m_requestTimer->setSingleShot(true);
    m_requestTimer->setTimerType(Qt::PreciseTimer);
    m_statsTimer = new QTimer(this);
    m_statsTimer->setInterval(StatsIntervalMs);
    const bool tunnel = !m_tunnel.url().isEmpty();
    if (tunnel) {
        m_ws = new QWebSocket(QString(), QWebSocketProtocol::VersionLatest, this);
        connect(m_ws, &QWebSocket::connected, this, &VncViewerWorker::onSocketConnected);
        connect(m_ws, &QWebSocket::binaryMessageReceived, this, &VncViewerWorker::onData);
        connect(m_ws, &QWebSocket::disconnected, this, &VncViewerWorker::onTunnelClosed);
        // Неудачное открытие приходит только ошибкой; код закрытия к этому времени уже известен.
        connect(m_ws, &QWebSocket::errorOccurred, this, [this](QAbstractSocket::SocketError) {
            QMetaObject::invokeMethod(this, &VncViewerWorker::onTunnelClosed, Qt::QueuedConnection);
        });
    } else {
        m_socket = new QTcpSocket(this);
        connect(m_socket, &QTcpSocket::connected, this, &VncViewerWorker::onSocketConnected);
        connect(m_socket, &QTcpSocket::readyRead, this, &VncViewerWorker::onReadyRead);
        connect(m_socket, &QTcpSocket::errorOccurred, this, &VncViewerWorker::onSocketError);
    }
    connect(m_connectTimer, &QTimer::timeout, this, [this, tunnel] {
        fail(tunnel ? QStringLiteral("Ядро программы не отвечает") : QStringLiteral("%1:%2 не отвечает").arg(m_host).arg(m_port));
    });
    connect(m_handshakeTimer, &QTimer::timeout, this, [this] { fail(QStringLiteral("Сервер VNC не отвечает")); });
    connect(m_requestTimer, &QTimer::timeout, this, &VncViewerWorker::requestUpdate);
    connect(m_statsTimer, &QTimer::timeout, this, [this] {
        const qint64 now = m_clock.elapsed();
        const double elapsed = qMax<qint64>(1, now - m_lastStats) / 1000.0;
        emit stats(m_frames / elapsed, m_bytes * 8 / 1000.0 / elapsed);
        m_frames = 0;
        m_bytes = 0;
        m_lastStats = now;
    });
    if (stopped()) {
        shutdown();
        return;
    }
    m_connectTimer->start(ConnectTimeoutMs);
    if (m_ws)
        m_ws->open(m_tunnel);
    else
        m_socket->connectToHost(m_host, m_port);
}

void VncViewerWorker::shutdown()
{
    if (m_finished)
        return;
    m_finished = true;
    m_stopped.store(true);
    if (m_socket) {
        m_socket->disconnect(this);
        m_socket->abort();
    }
    if (m_ws) {
        m_ws->disconnect(this);
        m_ws->abort();
    }
    for (QTimer *timer : {m_connectTimer, m_handshakeTimer, m_requestTimer, m_statsTimer}) {
        if (timer)
            timer->stop();
    }
    m_password.fill(QChar(0));
    m_password.clear();
    m_handshake.reset();
    // Незаконченные передачи файлов: окно получает итог, принятое наполовину удаляется.
    m_files.send = nullptr;
    m_files.connectionLost();
    // Сокет и таймеры живут в потоке соединения: они удаляются в нём при его завершении.
    for (QObject *child : children())
        child->deleteLater();
    if (m_thread && QThread::currentThread() == m_thread)
        m_thread->quit();
}

void VncViewerWorker::fail(const QString &message, bool needPassword)
{
    if (m_finished)
        return;
    if (!stopped())
        emit failed(message, needPassword);
    shutdown();
}

void VncViewerWorker::onSocketConnected()
{
    m_connectTimer->stop();
    if (m_socket) {
        m_socket->setSocketOption(QAbstractSocket::LowDelayOption, 1);
        m_socket->setSocketOption(QAbstractSocket::KeepAliveOption, 1);
    }
    if (stopped()) {
        shutdown();
        return;
    }
    m_handshake = std::make_unique<RfbHandshake>(m_password);
    m_password.fill(QChar(0));
    m_password.clear();
    m_handshakeTimer->start(m_ws ? TunnelHandshakeTimeoutMs : HandshakeTimeoutMs);
}

void VncViewerWorker::onSocketError()
{
    if (m_finished)
        return;
    const QAbstractSocket::SocketError error = m_socket->error();
    if (!m_handshake && !m_streaming) {
        // Подключение ещё не установлено.
        if (error == QAbstractSocket::ConnectionRefusedError) {
            fail(QStringLiteral("Порт %1 на %2 закрыт: VNC-сервер не запущен").arg(m_port).arg(m_host));
        } else if (error == QAbstractSocket::HostNotFoundError) {
            fail(QStringLiteral("Не удалось разрешить имя %1").arg(m_host));
        } else if (error == QAbstractSocket::SocketTimeoutError) {
            fail(QStringLiteral("%1:%2 не отвечает").arg(m_host).arg(m_port));
        } else {
            fail(QStringLiteral("Нет соединения с %1:%2: %3").arg(m_host).arg(m_port).arg(m_socket->errorString()));
        }
        return;
    }
    if (error == QAbstractSocket::RemoteHostClosedError)
        fail(QStringLiteral("Сервер VNC закрыл соединение"));
    else
        fail(QStringLiteral("Соединение прервано: %1").arg(m_socket->errorString()));
}

void VncViewerWorker::onTunnelClosed()
{
    if (m_finished || !m_ws)
        return;
    // Отказ ядра или ноды до начала потока - код приложения (4000..4999) с причиной для человека.
    const int code = int(m_ws->closeCode());
    const QString reason = m_ws->closeReason();
    if (code >= 4000 && code <= 4999 && !reason.isEmpty() && reason != QLatin1String("unauthorized")) {
        fail(reason);
        return;
    }
    if (code == 4001 || reason == QLatin1String("unauthorized")) {
        fail(QStringLiteral("Ядро программы не приняло подключение"));
        return;
    }
    if (!m_handshake && !m_streaming) {
        fail(QStringLiteral("Нет соединения с ядром программы: %1").arg(m_ws->errorString()));
        return;
    }
    fail(reason.isEmpty() ? QStringLiteral("Сервер VNC закрыл соединение") : reason);
}

void VncViewerWorker::write(const QByteArray &data)
{
    if (m_finished)
        return;
    if (m_ws)
        m_ws->sendBinaryMessage(data);
    else if (m_socket)
        m_socket->write(data);
}

void VncViewerWorker::onReadyRead()
{
    if (m_finished)
        return;
    onData(m_socket->readAll());
}

void VncViewerWorker::onData(const QByteArray &data)
{
    if (m_finished)
        return;
    if (data.isEmpty())
        return;
    m_bytes += data.size();
    if (!m_streaming) {
        if (!m_handshake)
            return;
        const RfbHandshake::Result result = m_handshake->feed(data);
        const QByteArray out = m_handshake->takeOutgoing();
        if (!out.isEmpty())
            write(out);
        if (result == RfbHandshake::Result::Failed) {
            const RfbError error = m_handshake->error();
            fail(error.message, error.auth);
            return;
        }
        if (result == RfbHandshake::Result::Done) {
            m_handshakeTimer->stop();
            startStream(m_handshake->takeLeftover());
        }
        return;
    }
    QList<Event> events;
    const bool ok = m_parser->feed(data, &events);
    handle(events);
    if (!ok)
        fail(m_parser->error());
}

void VncViewerWorker::startStream(const QByteArray &leftover)
{
    const ServerInit init = m_handshake->serverInit();
    m_handshake.reset();
    if (stopped()) {
        shutdown();
        return;
    }
    m_streaming = true;
    write(msgSetPixelFormat(m_pixelFormat));
    write(msgSetEncodings(encodings()));
    resizeImage(init.width, init.height);
    m_parser = std::make_unique<RfbStreamParser>(init.width, init.height, m_pixelFormat);
    emit connected(init.name, init.width, init.height);
    requestUpdate();
    m_lastStats = m_clock.elapsed();
    m_statsTimer->start();
    flushQueue();
    if (!leftover.isEmpty()) {
        QList<Event> events;
        const bool ok = m_parser->feed(leftover, &events);
        handle(events);
        if (!ok)
            fail(m_parser->error());
    }
}

void VncViewerWorker::flushQueue()
{
    QList<OutItem> items;
    {
        QMutexLocker locker(&m_outLock);
        m_flushPosted = false;
        // До конца входа сообщения ждут: серверу их ещё нельзя отправлять.
        if (!m_streaming || m_finished)
            return;
        items.swap(m_out);
    }
    for (const OutItem &item : items) {
        if (m_finished)
            return;
        switch (item.kind) {
        case Kind::Raw:
            write(item.data);
            break;
        case Kind::Clipboard:
            if (m_clipboard.enabled) {
                for (const QByteArray &message : m_clipboard.announce(item.text))
                    write(message);
            } else {
                m_clipboard.localText = item.text;
                write(msgClientCutText(item.text));
            }
            break;
        case Kind::Full:
            m_fullUpdate = true;
            break;
        case Kind::DesktopSize:
            m_pendingSize = item.size;
            sendRecoverySize();
            break;
        case Kind::Scale:
            if (item.value != m_scale) {
                m_scale = item.value;
                sendScale();
            }
            break;
        case Kind::CursorShape:
            if (bool(item.value) != m_cursorShape) {
                m_cursorShape = bool(item.value);
                sendEncodings();
            }
            break;
        case Kind::Quality:
            if (item.value != m_quality) {
                m_quality = item.value;
                sendEncodings();
            }
            break;
        case Kind::Codec:
            if (Codec(item.value) != m_codec) {
                m_codec = Codec(item.value);
                sendEncodings();
            }
            break;
        case Kind::PushFiles:
            m_files.push(item.value, item.paths);
            break;
        case Kind::FetchFiles: {
            const QString root = clipboardFilesRoot();
            // Вставка из прежних передач давно закончена; свежие (другие окна) остаются.
            removeOldTransfers(root, 12 * 3600);
            m_files.fetch(item.value, item.offer, root);
            break;
        }
        case Kind::CancelTransfer:
            m_files.cancel(item.value);
            break;
        case Kind::Fps:
            m_maxFps = item.value;
            if (m_requestTimer->isActive()) {
                m_requestTimer->stop();
                scheduleRequest();
            }
            break;
        }
    }
}

void VncViewerWorker::sendEncodings()
{
    write(msgSetEncodings(encodings()));
}

void VncViewerWorker::sendScale()
{
    // Размер кадра для kmsvnc от версии 3; другим серверам ничего не отправляется.
    if (m_scalingVersion < ServerScalingVersion)
        return;
    const int divisor = scaleDivisor(m_scale, m_fullWidth);
    if (divisor <= 1)
        write(msgServerScaling(0, 0));
    else
        write(msgServerScaling(m_fullWidth / divisor, m_fullHeight / divisor));
    // Полный запрос будит отправку на сервере: kmsvnc 0.0.6-12 после смены размера
    // ждал изменения экрана, и на неподвижном экране новый размер (а с ним кадр и
    // верная мышь) не приходил.
    m_fullUpdate = true;
    requestUpdate();
}

void VncViewerWorker::sendRecoverySize()
{
    if (!m_screenId || m_pendingSize.isEmpty())
        return;
    const QSize size = m_pendingSize;
    m_pendingSize = {};
    // Размер кадра меняем только после подтверждения сервера. При отказе
    // остаётся локальное масштабирование, повторно тот же запрос не шлём.
    if (size != frameSize())
        write(msgSetDesktopSize(size, *m_screenId, m_screenFlags));
}

void VncViewerWorker::requestUpdate()
{
    if (m_finished)
        return;
    QSize size;
    {
        QMutexLocker locker(&m_lock);
        size = m_image.size();
    }
    write(msgUpdateRequest(!m_fullUpdate, 0, 0, size.width(), size.height()));
    m_fullUpdate = false;
    m_requestTimer->stop();
    m_lastRequest = m_clock.elapsed();
}

void VncViewerWorker::scheduleRequest()
{
    // Следующий запрос кадра: сразу или не раньше 1/maxFps после прошлого.
    if (m_maxFps <= 0) {
        requestUpdate();
        return;
    }
    const qint64 due = m_lastRequest + 1000 / m_maxFps;
    const qint64 now = m_clock.elapsed();
    if (now >= due)
        requestUpdate();
    else
        m_requestTimer->start(int(due - now));
}

void VncViewerWorker::resizeImage(int width, int height)
{
    QImage image(width, height, m_imageFormat);
    image.fill(0);
    {
        QMutexLocker locker(&m_lock);
        m_image = image;
    }
    m_fullUpdate = true;
    emit resized(width, height);
}

void VncViewerWorker::handle(QList<Event> &events)
{
    QRect dirty;
    for (Event &event : events) {
        if (m_finished)
            return;
        const QRect area(event.x, event.y, event.width, event.height);
        switch (event.type) {
        case Event::RawRect: {
            QMutexLocker locker(&m_lock);
            writeRect(event);
            dirty = dirty.united(area);
            break;
        }
        case Event::FillRect:
        case Event::JpegRect:
        case Event::RgbRect:
        case Event::PaletteRect:
            if (!drawTight(event)) {
                fail(QStringLiteral("Сервер VNC прислал повреждённый JPEG"));
                return;
            }
            dirty = dirty.united(area);
            break;
        case Event::ScalingInfo: {
            m_scalingVersion = event.version;
            m_fullWidth = event.width;
            m_fullHeight = event.height;
            emit serverScaling(event.width, event.height, event.version >= ServerScalingVersion);
            sendScale();
            break;
        }
        case Event::CopyRect: {
            QMutexLocker locker(&m_lock);
            const QImage piece = m_image.copy(event.srcX, event.srcY, event.width, event.height);
            QPainter painter(&m_image);
            painter.setCompositionMode(QPainter::CompositionMode_Source);
            painter.drawImage(event.x, event.y, piece);
            painter.end();
            dirty = dirty.united(area);
            break;
        }
        case Event::UpdateDone:
            if (!dirty.isEmpty()) {
                emit frameUpdated(dirty);
                ++m_frames;
            }
            dirty = QRect();
            scheduleRequest();
            break;
        case Event::Resize:
            resizeImage(event.width, event.height);
            dirty = QRect();
            break;
        case Event::Screens:
            m_screenId.reset();
            if (event.screens.size() == 1) {
                m_screenId = event.screenId;
                m_screenFlags = event.flags;
                sendRecoverySize();
            }
            emit screensChanged(event.screens);
            break;
        case Event::CursorShape:
            emit cursorChanged(cursorImage(event), event.x, event.y);
            break;
        case Event::PointerPos:
            emit pointerMoved(event.x, event.y);
            break;
        case Event::ClipboardText:
            emit clipboardReceived(event.text);
            break;
        case Event::ExtClipboard: {
            std::optional<QString> text;
            for (const QByteArray &message : m_clipboard.onMessage(event.flags, event.data, &text))
                write(message);
            if (text)
                emit clipboardReceived(*text);
            break;
        }
        case Event::Bell:
            emit bell();
            break;
        case Event::FilesJson:
            m_files.onJson(event.data);
            break;
        case Event::FilesData:
            m_files.onData(event.flags, event.data);
            break;
        case Event::VeyonMessage: {
            const std::optional<VeyonFeature> feature = parseVeyonFeature(event.data);
            if (!feature)
                break;
            if (feature->uid == QLatin1String(VeyonUserInfoUid)) {
                emit veyonUser(feature->arguments.value(QStringLiteral("0")).toString(),
                               feature->arguments.value(QStringLiteral("1")).toString());
            } else if (feature->uid == QLatin1String(VeyonQueryScreensUid)) {
                QStringList names;
                QList<QRect> geometries;
                for (const QVariant &item : feature->arguments.value(QStringLiteral("3")).toList()) {
                    const QVariantMap screen = item.toMap();
                    const QRect geometry = screen.value(QStringLiteral("geometry")).toRect();
                    if (geometry.isValid() && names.size() < MaxScreens) {
                        names << screen.value(QStringLiteral("name")).toString();
                        geometries << geometry;
                    }
                }
                emit veyonScreens(names, geometries);
            }
            break;
        }
        }
    }
    if (!dirty.isEmpty())
        emit frameUpdated(dirty);
}

bool VncViewerWorker::drawTight(const Event &event)
{
    if (event.type == Event::FillRect) {
        QMutexLocker locker(&m_lock);
        QPainter painter(&m_image);
        painter.setCompositionMode(QPainter::CompositionMode_Source);
        painter.fillRect(QRect(event.x, event.y, event.width, event.height), QColor::fromRgb(0xFF000000u | event.color));
        painter.end();
        return true;
    }
    QImage image;
    if (event.type == Event::JpegRect) {
        image = QImage::fromData(event.data, "JPEG");
        if (image.isNull() || image.width() != event.width || image.height() != event.height)
            return false;
    } else if (event.type == Event::RgbRect) {
        image = QImage(reinterpret_cast<const uchar *>(event.data.constData()), event.width, event.height,
                       event.width * 3, QImage::Format_RGB888);
    } else if (event.bits == 1) {
        image = QImage(reinterpret_cast<const uchar *>(event.data.constData()), event.width, event.height,
                       (event.width + 7) / 8, QImage::Format_Mono);
        image.setColorTable(colorTable(event.colors, 2));
    } else {
        image = QImage(reinterpret_cast<const uchar *>(event.data.constData()), event.width, event.height, event.width,
                       QImage::Format_Indexed8);
        image.setColorTable(colorTable(event.colors, 256));
    }
    QMutexLocker locker(&m_lock);
    QPainter painter(&m_image);
    painter.setCompositionMode(QPainter::CompositionMode_Source);
    painter.drawImage(event.x, event.y, image);
    painter.end();
    return true;
}

void VncViewerWorker::writeRect(const Event &event)
{
    // Скопировать строки области в кадр; вызывать под m_lock.
    const int bpp = m_pixelFormat.bytesPerPixel();
    const qsizetype stride = m_image.bytesPerLine();
    const qsizetype rowBytes = qsizetype(event.width) * bpp;
    uchar *bits = m_image.bits();
    const char *data = event.data.constData();
    if (event.x == 0 && rowBytes == stride) {
        std::memcpy(bits + qsizetype(event.y) * stride, data, size_t(event.data.size()));
        return;
    }
    uchar *row = bits + qsizetype(event.y) * stride + qsizetype(event.x) * bpp;
    for (int y = 0; y < event.height; ++y) {
        std::memcpy(row, data + y * rowBytes, size_t(rowBytes));
        row += stride;
    }
}

QImage VncViewerWorker::cursorImage(const Event &event) const
{
    // Курсор ARGB32 из пикселей и битовой маски; пустой курсор - пустой QImage.
    if (!event.width || !event.height)
        return {};
    const int bpp = m_pixelFormat.bytesPerPixel();
    QImage source(reinterpret_cast<const uchar *>(event.data.constData()), event.width, event.height,
                  event.width * bpp, m_imageFormat);
    QImage argb = source.convertToFormat(QImage::Format_ARGB32);
    const int maskStride = (event.width + 7) / 8;
    for (int y = 0; y < event.height; ++y) {
        auto *line = reinterpret_cast<QRgb *>(argb.scanLine(y));
        const auto *mask = reinterpret_cast<const quint8 *>(event.mask.constData()) + y * maskStride;
        for (int x = 0; x < event.width; ++x) {
            const bool visible = mask[x >> 3] & (0x80 >> (x & 7));
            line[x] = visible ? (line[x] | 0xFF000000u) : (line[x] & 0x00FFFFFFu);
        }
    }
    return argb;
}

} // namespace dno::vnc
