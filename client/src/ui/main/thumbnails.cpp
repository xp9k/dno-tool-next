#include "ui/main/thumbnails.h"

#include "ui/common/icons.h"

#include <QHash>
#include <QPainter>
#include <QSvgRenderer>

#include <memory>

namespace dno::thumbs {

namespace {

struct Cache {
    QString overlayKey;
    std::unique_ptr<QSvgRenderer> overlay;
    QString underlayKey;
    QPixmap underlay;
};

Cache &cache()
{
    static Cache instance;
    return instance;
}

QSvgRenderer *overlayRenderer(const QString &name)
{
    if (name.isEmpty())
        return nullptr;
    Cache &c = cache();
    const QString key = icons::theme() + QLatin1Char('/') + name;
    if (c.overlay && c.overlayKey == key && c.overlay->isValid())
        return c.overlay.get();
    const QByteArray data = icons::fileBytes(name);
    if (data.isEmpty())
        return nullptr;
    auto renderer = std::make_unique<QSvgRenderer>(data);
    if (!renderer->isValid())
        return nullptr;
    c.overlay = std::move(renderer);
    c.overlayKey = key;
    return c.overlay.get();
}

QPixmap underlayPixmap(const QString &name)
{
    if (name.isEmpty())
        return {};
    Cache &c = cache();
    const QString key = icons::theme() + QLatin1Char('/') + name;
    if (!c.underlay.isNull() && c.underlayKey == key)
        return c.underlay;
    QPixmap pixmap;
    if (!pixmap.loadFromData(icons::fileBytes(name)))
        return {};
    c.underlay = pixmap;
    c.underlayKey = key;
    return pixmap;
}

QPixmap composePlain(const QPixmap &frame, int targetWidth, int targetHeight)
{
    int thumbHeight = int(targetWidth * 9.0 / 16.0);
    if (thumbHeight > targetHeight)
        thumbHeight = targetHeight;
    const QPixmap scaled = frame.scaled(QSize(targetWidth, thumbHeight), Qt::KeepAspectRatio, Qt::SmoothTransformation);
    QPixmap result(targetWidth, targetHeight);
    result.fill(Qt::transparent);
    QPainter painter(&result);
    painter.drawPixmap(0, (targetHeight - scaled.height()) / 2, scaled);
    painter.end();
    return result;
}

QPixmap composeMonitor(const QPixmap &frame, int targetWidth, int targetHeight)
{
    // Отверстие экрана из координат SVG в плитку: viewBox растягивается без сохранения
    // пропорций (как online/offline у QIcon), поэтому масштабы по осям раздельные.
    const icons::ThumbnailLayout layout = icons::thumbnailLayout();
    const double scaleX = targetWidth / layout.viewBox.width();
    const double scaleY = targetHeight / layout.viewBox.height();
    const QRectF hole((layout.hole.x() - layout.viewBox.x()) * scaleX, (layout.hole.y() - layout.viewBox.y()) * scaleY,
                      layout.hole.width() * scaleX, layout.hole.height() * scaleY);
    QPixmap result(targetWidth, targetHeight);
    result.fill(Qt::transparent);
    QPainter painter(&result);
    painter.setRenderHint(QPainter::SmoothPixmapTransform, true);
    painter.setRenderHint(QPainter::Antialiasing, true);
    // Слой 1: подложка темы.
    const QPixmap underlay = underlayPixmap(layout.underlay);
    if (!underlay.isNull())
        painter.drawPixmap(0, 0, targetWidth, targetHeight, underlay);
    // Слой 2: кадр заполняет отверстие целиком, лишнее обрезается.
    const QPixmap scaled = frame.scaled(QSize(int(hole.width()), int(hole.height())), Qt::KeepAspectRatioByExpanding,
                                        Qt::SmoothTransformation);
    painter.save();
    painter.setClipRect(hole);
    painter.drawPixmap(int(hole.x() + (hole.width() - scaled.width()) / 2),
                       int(hole.y() + (hole.height() - scaled.height()) / 2), scaled);
    painter.restore();
    // Слой 3: рамка темы поверх.
    if (QSvgRenderer *renderer = overlayRenderer(layout.overlay)) {
        renderer->setAspectRatioMode(Qt::IgnoreAspectRatio);
        renderer->render(&painter, QRectF(0, 0, targetWidth, targetHeight));
    }
    painter.end();
    return result;
}

} // namespace

QPixmap compose(const QPixmap &frame, int targetWidth, int targetHeight, bool plain)
{
    if (frame.isNull() || targetWidth <= 0 || targetHeight <= 0)
        return {};
    return plain ? composePlain(frame, targetWidth, targetHeight) : composeMonitor(frame, targetWidth, targetHeight);
}

void resetCache()
{
    Cache &c = cache();
    c.overlay.reset();
    c.overlayKey.clear();
    c.underlay = QPixmap();
    c.underlayKey.clear();
}

QString errorText(const QString &backend, const QString &status)
{
    static const QHash<QString, QString> messages{
        {QStringLiteral("unavailable"), QStringLiteral("источник недоступен")},
        {QStringLiteral("auth_failed"), QStringLiteral("ошибка аутентификации")},
        {QStringLiteral("timeout"), QStringLiteral("таймаут получения кадра")},
        {QStringLiteral("protocol_error"), QStringLiteral("ошибка протокола")},
        {QStringLiteral("unsupported"), QStringLiteral("неподдерживаемый протокол или источник")},
    };
    return QStringLiteral("Миниатюры %1: %2")
        .arg(backend == QLatin1String("vnc") ? QStringLiteral("VNC") : QStringLiteral("Veyon"),
             messages.value(status, QStringLiteral("кадр недоступен")));
}

} // namespace dno::thumbs
