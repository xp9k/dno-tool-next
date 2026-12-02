#pragma once

// Встроенный просмотр камер: QMediaPlayer (FFmpeg из Qt Multimedia) в QVideoSink, кадры
// прореживаются до заданной частоты. При выводе Qt Quick поток отдаёт сам кадр без копирования
// пикселей (`cameravideo.h`), иначе изображение, уменьшенное до плитки. Повтор подключения
// 1-2-4-8-15 с. Адрес RTSP с учётными данными окно получает у ядра и в журнал не пишет.
//
// Кадр обрабатывается в потоке декодера (прямое соединение с QVideoSink), а не в GUI-потоке:
// преобразование и масштабирование полного кадра 1080p при шести и более камерах занимало
// GUI-поток целиком, очередь сигналов росла вместе с удерживаемыми кадрами и поверхностями
// декодера. В GUI уходит не больше одного готового кадра на поток (новый заменяет
// недоставленный), поэтому очередь не растёт, даже если окно не успевает.

#include <QHash>
#include <QImage>
#include <QMutex>
#include <QObject>
#include <QPointer>
#include <QSize>
#include <QString>
#include <QWaitCondition>

#include "ui/cameras/cameravideo.h"

class QMediaPlayer;
class QRhi;
class QTimer;
class QVideoFrame;
class QVideoSink;

namespace dno {

// Вариант декодирования просмотра: значение настройки camera_preview_decoding, название и пояснение.
struct PreviewDecoder {
    QString value;
    QString title;
    QString hint;
    // После probePreviewDecoders(): доступен ли на этой машине и почему (у «Авто» - что будет выбрано).
    bool available = true;
    QString reason;
};

// Варианты, которые поддерживает эта машина: первым "gpu" (авто), последним "cpu" (программное).
// Linux: VA-API, NVDEC (CUDA) - только при видеокарте NVIDIA; Windows: D3D11VA. Доступность на этой
// машине - probePreviewDecoders().
QList<PreviewDecoder> previewDecoders();
// Те же варианты с проверкой устройств (decoderprobe.h). Медленно: вызывать не в GUI-потоке;
// результат запоминается на время работы программы.
QList<PreviewDecoder> probePreviewDecoders();

// Типы устройств декодирования для Qt Multimedia (QT_FFMPEG_DECODING_HW_DEVICE_TYPES) по выбору:
// пустая строка - выбор Qt, "," - только программное. Авто на Linux с видеокартой NVIDIA - "cuda"
// (NVDEC): nvidia-vaapi-driver ронял процесс, когда кадр VA-API читался в память (vaGetImage при
// выводе изображением, МОС 13, GTX 1060); `DNO_CAMERA_HW_DECODING=1` оставляет авто выбор Qt.
// Значение, заданное администратором в окружении до запуска, авто не перезаписывает.
QByteArray previewDeviceTypes(const QString &decoding);

// Декодер на время работы программы. Qt Multimedia читает типы устройств один раз, при загрузке
// плагина FFmpeg (первый QMediaPlayer или QAudioSink), поэтому вызывается при запуске до этого;
// смена настройки применяется после перезапуска. Неизвестное значение - авто.
void preparePreviewDecoding(const QString &decoding);
// Декодер, выбранный при запуске (значение из previewDecoders()).
QString activePreviewDecoding();

// Транспорт RTSP для Qt Multimedia (QT_FFMPEG_RTSP_TRANSPORT): читается при открытии источника,
// меняется только при реальной смене (putenv гонится с чтением окружения в потоках декодера).
void preparePreviewEnvironment(const QString &transport);

// Один поток камеры.
class CameraStream : public QObject
{
    Q_OBJECT

public:
    CameraStream(const QString &iid, const QString &url, QObject *parent = nullptr);
    ~CameraStream() override;

    QString iid() const { return m_iid; }
    QString url() const { return m_url; }
    void setPresentation(QSize size, int fps);
    // QRhi вывода: аппаратные кадры декодера готовятся для него (без копирования в память).
    void setOutputRhi(QRhi *rhi);
    void start(const QString &transport);
    void stop();

signals:
    // received - время последнего кадра (секунды эпохи), 0 - кадров ещё нет.
    void updated(const QString &iid, const dno::CameraPicture &picture, QSize sourceSize, double received,
                 const QString &state);

private:
    struct Ready {
        CameraPicture picture;
        QSize source;
        double received = 0;
        QString state;
        bool valid = false;
    };

    void connectSource();
    void frame(const QVideoFrame &frame);  // поток декодера
    void deliver();                        // GUI-поток: отдать последний готовый кадр
    void scheduleRetry();
    void watch();

    QString m_iid;
    QString m_url;
    QString m_transport = QStringLiteral("tcp");
    // Поля ниже читает и пишет и GUI-поток, и поток декодера: под m_lock.
    mutable QMutex m_lock;
    QWaitCondition m_idle;
    int m_active = 0;  // обработчиков кадра в работе; stop() ждёт нуль
    QSize m_size{1920, 1080};
    int m_fps = 25;
    qint64 m_nextFrameMs = 0;
    qint64 m_activityMs = 0;
    double m_received = 0;
    int m_delay = 1;
    bool m_stopped = false;
    bool m_delivering = false;  // запрос deliver() уже стоит в очереди GUI
    Ready m_ready;
    QString m_state;
    QMediaPlayer *m_player;
    QVideoSink *m_sink;
    QTimer *m_retry;
    QTimer *m_watchdog;
};

// Видимые потоки окна: не больше 16, лишние останавливаются, совпадающие продолжаются.
class CameraPreviewController : public QObject
{
    Q_OBJECT

public:
    struct Target {
        QString url;
        QSize size;
    };

    using QObject::QObject;

    void setCameras(const QHash<QString, Target> &targets, const QString &transport, int fps);
    void stop();
    void setOutputRhi(QRhi *rhi);
    int streamCount() const { return int(m_streams.size()); }
    CameraStream *stream(const QString &iid) const { return m_streams.value(iid); }

signals:
    void updated(const QString &iid, const dno::CameraPicture &picture, QSize sourceSize, double received,
                 const QString &state);

private:
    QHash<QString, CameraStream *> m_streams;
    QString m_transport;
    QRhi *m_rhi = nullptr;
};

} // namespace dno
