#pragma once

// Рабочий поток окна VNC: соединение, декодирование кадра и отправка ввода.
//
// Кадр хранится в QImage (формат совпадает с форматом пикселей RFB) и меняется только
// под lock(); окно рисует его под той же блокировкой. Области Tight (JPEG, палитра,
// RGB888, заливка) переводит в формат кадра Qt. Ввод из GUI-потока кладётся в очередь,
// поэтому GUI никогда не ждёт сеть. Объект живёт в своём QThread; после завершения
// потока (stop() или обрыв) он удаляется в GUI-потоке, поэтому QPointer на него в окне
// надёжен.

#include "vnc/clipfiles.h"
#include "vnc/rfb.h"

#include <QElapsedTimer>
#include <QImage>
#include <QList>
#include <QMutex>
#include <QNetworkRequest>
#include <QObject>
#include <QPointer>
#include <QRect>
#include <QString>

#include <atomic>
#include <memory>

class QTcpSocket;
class QThread;
class QWebSocket;
class QTimer;

namespace dno::vnc {

// Качество JPEG (Tight) по умолчанию; меньше 0 - без потерь.
constexpr int DefaultQuality = 6;
// Разрешение кадра от сервера: ScaleAuto или целый делитель экрана (1 - исходное).
// Делитель только целый: усреднение libvncserver при дробном обрезает край.
constexpr int ScaleAuto = 0;
constexpr int MaxScaleDivisor = 4;
constexpr int AutoScaleWidth = 2560;
// Ограничение частоты кадров (запросов обновления); 0 - без ограничения.
const QList<int> &fpsLimits();

bool validScale(int scale);
// Делитель кадра: ScaleAuto уменьшает экраны шире AutoScaleWidth.
int scaleDivisor(int scale, int fullWidth);
// Есть ли у Qt декодер JPEG (плагин imageformats).
bool jpegSupported();

class VncViewerWorker : public QObject
{
    Q_OBJECT

public:
    struct Options {
        QString host;
        quint16 port = 5900;
        QString password;
        bool lowColor = false;
        bool cursorShape = true;
        int quality = DefaultQuality;
        Codec codec = Codec::Tight;
        int scale = ScaleAuto;
        int maxFps = 0;
        // Хост ноды: поток RFB идёт через WebSocket-туннель ядра (запрос с адресом и
        // авторизацией даёт CoreConnection::webSocketRequest), host и port - только для подписей.
        QNetworkRequest tunnel;
    };

    explicit VncViewerWorker(const Options &options);
    ~VncViewerWorker() override;

    // GUI-поток: запустить поток соединения.
    void start();
    // GUI-поток: завершить соединение; не ждёт поток, объект удалится сам.
    void stop();
    // Дождаться завершения потоков всех окон (выход из программы).
    static void waitForAll(int msecs);

    QString host() const { return m_host; }
    quint16 port() const { return m_port; }

    // Кадр: читать только под lock().
    QMutex &lock() { return m_lock; }
    const QImage &image() const { return m_image; }
    QSize frameSize();

    // Потокобезопасный ввод и настройки (применяются в потоке соединения).
    void sendKey(quint32 keysym, bool down);
    // Движение без смены кнопок заменяет предыдущее неотправленное.
    void sendPointer(int mask, int x, int y);
    void sendClipboard(const QString &text);
    // Файлы через буфер обмена kmsvnc; id задаёт окно, ход приходит сигналом transferChanged.
    void pushFiles(int id, const QStringList &paths);
    void fetchFiles(int id, quint32 offer);
    void cancelTransfer(int id);
    // Форма курсора отдельно (управление) или в кадре (просмотр).
    void setCursorShape(bool enabled);
    void setQuality(int quality);
    void setCodec(Codec codec);
    // Разрешение (ScaleAuto или делитель); применяется, если kmsvnc его поддерживает.
    void setScale(int scale);
    // Только виртуальный дисплей установщика Recovery, после ExtendedDesktopSize.
    void setRecoverySize(QSize size);
    void setMaxFps(int fps);
    void requestFullUpdate();

signals:
    void connected(const QString &name, int width, int height);
    void resized(int width, int height);
    void frameUpdated(const QRect &rect);
    void screensChanged(const QList<QRect> &screens);
    void cursorChanged(const QImage &image, int hotX, int hotY);  // пустой QImage - курсора нет
    void pointerMoved(int x, int y);
    void clipboardReceived(const QString &text);
    // kmsvnc: можно ли передавать файлы (есть сеанс пользователя), предложение файлов с хоста
    // (files 0 - файлов в буфере хоста больше нет) и ход передачи.
    void filesAvailable(bool available, const QString &user);
    void filesOffered(const dno::vnc::FilesOffer &offer);
    void transferChanged(const dno::vnc::TransferStatus &status);
    void bell();
    void stats(double fps, double kbps);
    void failed(const QString &message, bool needPassword);
    // Масштаб на сервере (kmsvnc от версии 3): полный размер экрана и доступность.
    void serverScaling(int width, int height, bool supported);
    // Сведения Veyon Server (окно через туннель ядра к Veyon): пользователь сеанса и мониторы
    // (имена и геометрия в координатах рабочего стола сервера, могут быть отрицательными).
    void veyonUser(const QString &login, const QString &fullName);
    void veyonScreens(const QStringList &names, const QList<QRect> &geometries);

private:
    enum class Kind { Raw, Clipboard, Full, Scale, DesktopSize, CursorShape, Quality, Codec, Fps, PushFiles, FetchFiles,
                      CancelTransfer };
    struct OutItem {
        Kind kind;
        QByteArray data;
        QString text;
        int value = 0;
        QSize size = {};
        QStringList paths = {};
        quint32 offer = 0;
    };

    void run();
    void shutdown();
    void enqueue(OutItem item);
    void flushQueue();
    void fail(const QString &message, bool needPassword = false);
    void onSocketConnected();
    void onReadyRead();
    void onSocketError();
    void onTunnelClosed();
    void onData(const QByteArray &data);
    void startStream(const QByteArray &leftover);
    void handle(QList<Event> &events);
    void write(const QByteArray &data);
    void sendEncodings();
    void sendScale();
    void sendRecoverySize();
    void requestUpdate();
    void scheduleRequest();
    void resizeImage(int width, int height);
    void writeRect(const Event &event);
    bool drawTight(const Event &event);
    QImage cursorImage(const Event &event) const;
    QList<qint32> encodings() const;
    bool stopped() const { return m_stopped.load(); }

    const QString m_host;
    const quint16 m_port;
    const QNetworkRequest m_tunnel;
    QString m_password;
    const PixelFormat m_pixelFormat;
    const QImage::Format m_imageFormat;
    QThread *m_thread = nullptr;
    QTcpSocket *m_socket = nullptr;
    QWebSocket *m_ws = nullptr;
    QTimer *m_connectTimer = nullptr;
    QTimer *m_handshakeTimer = nullptr;
    QTimer *m_requestTimer = nullptr;
    QTimer *m_statsTimer = nullptr;
    std::unique_ptr<RfbHandshake> m_handshake;
    std::unique_ptr<RfbStreamParser> m_parser;
    ExtClipboardState m_clipboard;
    ClipboardFiles m_files;
    bool m_streaming = false;
    bool m_finished = false;

    QMutex m_lock;
    QImage m_image;

    QMutex m_outLock;
    QList<OutItem> m_out;
    bool m_flushPosted = false;
    std::atomic<bool> m_stopped{false};

    // Состояние потока соединения.
    bool m_fullUpdate = true;
    bool m_cursorShape;
    int m_quality;
    bool m_jpeg;
    Codec m_codec;
    int m_scale;
    int m_maxFps;
    QElapsedTimer m_clock;
    qint64 m_lastRequest = 0;
    int m_scalingVersion = 0;
    std::optional<quint32> m_screenId;
    quint32 m_screenFlags = 0;
    QSize m_pendingSize;
    int m_fullWidth = 0;
    int m_fullHeight = 0;
    qint64 m_bytes = 0;
    int m_frames = 0;
    qint64 m_lastStats = 0;
};

} // namespace dno::vnc
