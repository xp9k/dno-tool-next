#include "ui/cameras/cameravideo.h"

#include <QCoreApplication>
#include <QGuiApplication>
#include <QPainter>
#include <QQmlError>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickWidget>
#include <QQuickWindow>
#include <QSGRendererInterface>
#include <QThread>
#include <QVideoSink>

#include <atomic>

namespace dno {

namespace {

// -1 - не проверено, 0 - нет, 1 - есть.
std::atomic<int> g_gpuOutput{-1};
std::atomic<bool> g_gpuPreferred{true};

const QColor Background(0x10, 0x15, 0x1c);

QImage scaledImage(const QVideoFrame &frame, QSize target)
{
    QImage image = frame.toImage();
    if (!image.isNull() && target.isValid() && (image.width() > target.width() || image.height() > target.height()))
        image = image.scaled(target, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    return image;
}

// Один движок QML на все плитки: свой движок у каждой плитки - лишние память и время открытия.
QQmlEngine *sharedEngine()
{
    static QQmlEngine *engine = [] {
        auto *created = new QQmlEngine(qApp);
        return created;
    }();
    return engine;
}

// Подписи поверх видео: прозрачный виджет, мышь проходит к плитке.
class Overlay : public QWidget
{
public:
    explicit Overlay(QWidget *parent) : QWidget(parent)
    {
        setAttribute(Qt::WA_TransparentForMouseEvents);
        setAttribute(Qt::WA_NoSystemBackground);
    }

    std::function<void(QPainter &)> paint;

protected:
    void paintEvent(QPaintEvent *) override
    {
        if (!paint)
            return;
        QPainter painter(this);
        paint(painter);
    }
};

} // namespace

bool cameraGpuOutputAvailable()
{
    const int known = g_gpuOutput.load();
    if (known >= 0)
        return known == 1;
    // Поток декодера до первой проверки в GUI-потоке получает "нет".
    if (!qApp || QThread::currentThread() != qApp->thread())
        return false;
    bool ok = g_gpuPreferred.load() && qEnvironmentVariable("DNO_CAMERA_GPU_OUTPUT") != QLatin1String("0");
    const QString platform = QGuiApplication::platformName();
    if (platform == QLatin1String("offscreen") || platform == QLatin1String("minimal"))
        ok = false;
    // Программный рендер Qt Quick видео не рисует.
    if (QQuickWindow::graphicsApi() == QSGRendererInterface::Software)
        ok = false;
    int expected = -1;
    g_gpuOutput.compare_exchange_strong(expected, ok ? 1 : 0);
    return g_gpuOutput.load() == 1;
}

void disableCameraGpuOutput()
{
    g_gpuOutput.store(0);
}

void setCameraGpuOutputPreferred(bool preferred)
{
    g_gpuPreferred.store(preferred);
    if (!preferred)
        g_gpuOutput.store(0);
}

CameraPicture cameraPicture(const QVideoFrame &frame, QSize target, bool gpu)
{
    if (!frame.isValid())
        return {};
    if (!gpu)
        return scaledImage(frame, target);
    CameraPicture picture;
    picture.frame = frame;
    return picture;
}

// --- Плитка вывода ---------------------------------------------------------------------

CameraVideoWidget::CameraVideoWidget(QWidget *parent) : QWidget(parent)
{
    setAttribute(Qt::WA_TransparentForMouseEvents);
    m_quick = new QQuickWidget(sharedEngine(), this);
    m_quick->setAttribute(Qt::WA_TransparentForMouseEvents);
    m_quick->setClearColor(Background);
    m_quick->setResizeMode(QQuickWidget::SizeRootObjectToView);
    m_quick->setSource(QUrl(QStringLiteral("qrc:/dno/cameras/CameraVideo.qml")));
    m_root = m_quick->rootObject();
    if (m_root)
        m_sink = m_root->property("videoSink").value<QVideoSink *>();
    if (!m_sink) {
        QStringList errors;
        for (const QQmlError &error : m_quick->errors())
            errors.append(error.toString());
        qWarning("Вывод камер через Qt Quick недоступен: %s", qPrintable(errors.join(QStringLiteral("; "))));
        QMetaObject::invokeMethod(this, &CameraVideoWidget::fail, Qt::QueuedConnection);
    }
    connect(m_quick, &QQuickWidget::sceneGraphError, this, [this](QQuickWindow::SceneGraphError, const QString &message) {
        qWarning("Вывод камер через Qt Quick: %s", qPrintable(message));
        fail();
    });
    m_overlay = new Overlay(this);
    m_overlay->raise();
}

CameraVideoWidget::~CameraVideoWidget()
{
    // Последний кадр держит поверхность декодера: отпустить до удаления вывода.
    if (m_sink)
        m_sink->setVideoFrame(QVideoFrame());
}

void CameraVideoWidget::resizeEvent(QResizeEvent *event)
{
    QWidget::resizeEvent(event);
    m_quick->setGeometry(rect());
    m_overlay->setGeometry(rect());
}

void CameraVideoWidget::setOverlay(std::function<void(QPainter &)> overlay)
{
    static_cast<Overlay *>(m_overlay)->paint = std::move(overlay);
    m_overlay->update();
}

void CameraVideoWidget::updateOverlay()
{
    m_overlay->update();
}

QRhi *CameraVideoWidget::rhi() const
{
    return m_sink ? m_sink->rhi() : nullptr;
}

void CameraVideoWidget::setPicture(const CameraPicture &picture)
{
    if (!m_sink || !picture.frame.isValid())
        return;
    if (!m_checked && m_quick->quickWindow()) {
        // Тип графики известен после инициализации графа сцены: программный рендер видео не рисует.
        QSGRendererInterface *renderer = m_quick->quickWindow()->rendererInterface();
        if (renderer && renderer->graphicsApi() != QSGRendererInterface::Unknown) {
            m_checked = true;
            if (renderer->graphicsApi() == QSGRendererInterface::Software) {
                fail();
                return;
            }
        }
    }
    m_sink->setVideoFrame(picture.frame);
    if (!m_hasPicture) {
        m_hasPicture = true;
        m_overlay->update();
    }
}

void CameraVideoWidget::clearPicture()
{
    if (m_sink)
        m_sink->setVideoFrame(QVideoFrame());
    m_hasPicture = false;
    m_overlay->update();
}

void CameraVideoWidget::setDimmed(bool dimmed)
{
    if (dimmed == m_dimmed)
        return;
    m_dimmed = dimmed;
    if (m_root)
        m_root->setProperty("videoOpacity", dimmed ? 0.4 : 1.0);
}

void CameraVideoWidget::fail()
{
    disableCameraGpuOutput();
    emit failed();
}

} // namespace dno
