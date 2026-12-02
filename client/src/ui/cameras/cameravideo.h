#pragma once

// Вывод кадров камер через Qt Quick (VideoOutput в QQuickWidget). Кадр декодера (QVideoFrame)
// передаётся в sink вывода как есть: аппаратная поверхность (D3D11, VA-API) становится текстурой
// QRhi без копирования в память процессора, цвет и масштаб считает видеокарта. Преобразование
// QVideoFrame::toImage с масштабированием на процессоре и даже простая выгрузка кадра (map) при
// шести камерах 1080p давали основную нагрузку на CPU.
//
// Без Qt Quick на видеокарте (платформа offscreen, программный рендер Qt Quick, ошибка графа сцены,
// DNO_CAMERA_GPU_OUTPUT=0) кадр, как раньше, преобразуется в QImage, уменьшенный до плитки,
// в потоке декодера.

#include <QImage>
#include <QSize>
#include <QVideoFrame>
#include <QWidget>

#include <functional>

class QQuickWidget;
class QRhi;
class QVideoSink;

namespace dno {

// Кадр для вывода: исходный кадр декодера (Qt Quick) или готовое изображение.
struct CameraPicture {
    CameraPicture() = default;
    CameraPicture(const QImage &image) : image(image) {}  // NOLINT: неявное преобразование удобно окну и тестам

    bool isNull() const { return !frame.isValid() && image.isNull(); }
    QSize size() const { return frame.isValid() ? frame.size() : image.size(); }

    QVideoFrame frame;
    QImage image;
};

// Вывод через Qt Quick доступен (проверка в GUI-потоке, один раз); отказ вывода в плитке
// выключает его до конца работы программы.
bool cameraGpuOutputAvailable();
void disableCameraGpuOutput();
// Выбор пользователя (настройка camera_preview_output): false - всегда изображения. Задаётся при
// запуске до первого окна камер.
void setCameraGpuOutputPreferred(bool preferred);

// Кадр для показа (поток декодера): при gpu - сам кадр без копирования пикселей, иначе
// изображение, уменьшенное до target.
CameraPicture cameraPicture(const QVideoFrame &frame, QSize target, bool gpu);

// Плитка вывода: видео Qt Quick, поверх - подписи (рисует overlay).
class CameraVideoWidget : public QWidget
{
    Q_OBJECT

public:
    explicit CameraVideoWidget(QWidget *parent = nullptr);
    ~CameraVideoWidget() override;

    void setPicture(const CameraPicture &picture);
    void clearPicture();
    void setDimmed(bool dimmed);
    void setOverlay(std::function<void(QPainter &)> overlay);
    void updateOverlay();
    bool hasPicture() const { return m_hasPicture; }
    // QRhi вывода (после первой отрисовки): декодер получает его, чтобы кадры подходили к нему.
    QRhi *rhi() const;

signals:
    // Qt Quick рисует программно или граф сцены не создался: окно переходит на изображения.
    void failed();

protected:
    void resizeEvent(QResizeEvent *event) override;

private:
    void fail();

    QQuickWidget *m_quick = nullptr;
    QObject *m_root = nullptr;
    QVideoSink *m_sink = nullptr;
    QWidget *m_overlay = nullptr;
    bool m_hasPicture = false;
    bool m_dimmed = false;
    bool m_checked = false;
};

} // namespace dno
