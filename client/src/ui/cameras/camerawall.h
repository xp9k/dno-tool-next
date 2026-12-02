#pragma once

// Видеостена камер ЕЦХД: сетки 1, 4, 6, 6 с крупной ячейкой, 9 и 16 камер, страницы,
// независимые раскладки по режимам (пресеты сохраняются в виде окна), подписи и
// признак зависания кадра поверх изображения.

#include <QFrame>
#include <QHash>
#include <QImage>
#include <QList>
#include <QPixmap>
#include <QString>
#include <QStringList>
#include <QToolButton>
#include <QVariantMap>

#include "ui/cameras/cameravideo.h"

class QGridLayout;
class QTimer;

namespace dno {

// Камера для окна: данные из состояния ядра (без учётных данных).
struct CameraInfo {
    QString iid;
    QString address;
    QString cabinet;
    QString camera;
    QString caption;
    QString ipAddress;
    QString credentialError;
};

constexpr int CameraFocusLayout = 61;
const QList<int> &cameraViewModes();
const QList<int> &cameraGridModes();
// Ячейки раскладки: (строка, колонка, строк, колонок).
const QList<QList<int>> &cameraLayout(int mode);

QString formatDuration(double seconds);
void paintCameraOverlay(QPainter &painter, const QRect &rect, const QString &caption, const QString &recordingText,
                        bool recording, const QString &message);
QSize cameraFitSize(QSize source, QSize tile);

// Плюс по центру без смещения из-за метрик шрифта.
class CameraAddButton : public QToolButton
{
    Q_OBJECT

public:
    using QToolButton::QToolButton;

protected:
    void paintEvent(QPaintEvent *event) override;
};

// Кадр с сохранением пропорций, подписи и отметка зависания.
class CameraSurface : public QWidget
{
    Q_OBJECT

public:
    explicit CameraSurface(QWidget *parent = nullptr);

    void setCamera(const CameraInfo *camera);
    void setRecording(const QString &state, const QString &elapsed);
    void clear(const QString &message);
    void setFrame(const CameraPicture &picture, QSize sourceSize, const QString &message, bool stale);
    QString caption() const { return m_caption; }
    QString message() const { return m_message; }
    bool hasFrame() const { return m_hasFrame; }
    // Кадр выводится через Qt Quick (иначе изображением в paintEvent).
    bool usesGpuOutput() const { return m_video != nullptr; }
    bool isEmpty() const { return m_empty; }
    CameraAddButton *addButton() const { return m_addButton; }
    CameraVideoWidget *video() const { return m_video; }

signals:
    void activated();
    void chooseRequested();
    void resized();

protected:
    void paintEvent(QPaintEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;
    void mouseDoubleClickEvent(QMouseEvent *event) override;

private:
    QString recordingText() const;
    void paintPixmap(QPainter &painter);
    void paintOverlay(QPainter &painter);
    void refresh();
    void dropGpuOutput();

    CameraVideoWidget *m_video = nullptr;
    bool m_hasFrame = false;
    QPixmap m_pixmap;
    QSize m_sourceSize{1, 1};
    QString m_message = QStringLiteral("Камера не выбрана");
    bool m_stale = false;
    QString m_caption;
    QString m_recordingState;
    QString m_recordingElapsed;
    bool m_empty = true;
    CameraAddButton *m_addButton;
};

class CameraTile : public QFrame
{
    Q_OBJECT

public:
    CameraTile(int index, QWidget *parent = nullptr);

    void configure(const QList<CameraInfo> &cameras, const QString &iid);
    int index() const { return m_index; }
    QString iid() const { return m_iid; }
    CameraSurface *surface() const { return m_surface; }

signals:
    void chooseRequested(int index);
    void activated(const QString &iid);
    void menuRequested(int index, const QPoint &globalPos);

private:
    int m_index;
    QString m_iid;
    CameraSurface *m_surface;
};

class CameraWall : public QWidget
{
    Q_OBJECT

public:
    explicit CameraWall(QWidget *parent = nullptr);

    void restorePresets(const QVariant &presets, const QVariant &pages);
    QVariantMap presets() const;
    QVariantMap pages() const;
    void setSingleCamera(const QString &iid);
    void configure(const QList<CameraInfo> &cameras, int mode, const QString &anchor = QString());
    QHash<QString, QSize> previewSizes(QSize maximum) const;
    bool canMove(int delta) const;
    void move(int delta);
    QList<CameraInfo> availableCameras(int index) const;
    void choose(int index, const QString &iid);
    QList<CameraInfo> visibleCameras() const;
    void updateFrame(const QString &iid, const CameraPicture &picture, QSize sourceSize, double received,
                     const QString &state);
    void updateRecording(const QString &iid, const QString &state, const QString &elapsed);
    // QRhi вывода Qt Quick (nullptr, пока плитки не нарисованы или вывод изображениями).
    QRhi *videoRhi() const;
    const QList<CameraTile *> &tiles() const { return m_tiles; }
    int mode() const { return m_mode; }
    int page() const { return m_page; }

signals:
    void visibleChanged();
    void presetsChanged();
    void focusRequested(const QString &iid);
    void chooseRequested(int index);
    void menuRequested(int index, const QPoint &globalPos);

protected:
    void resizeEvent(QResizeEvent *event) override;
    bool event(QEvent *event) override;

private:
    void rebuild();
    int pageCount(int mode) const;
    static QString key(int mode, int page) { return QStringLiteral("%1:%2").arg(mode).arg(page); }

    int m_mode = 4;
    int m_count = 4;
    int m_page = 0;
    QList<CameraInfo> m_cameras;
    QList<CameraTile *> m_tiles;
    QHash<QString, QStringList> m_assignments;  // "режим:страница" -> камеры ячеек
    QHash<int, int> m_pages;
    QTimer *m_resizeTimer;
    QGridLayout *m_grid;
};

} // namespace dno
