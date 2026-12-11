#include "ui/tools/partitionbar.h"

#include <QHelpEvent>
#include <QKeyEvent>
#include <QLocale>
#include <QMouseEvent>
#include <QPainter>
#include <QToolTip>

#include <algorithm>
#include <cmath>

namespace dno {

namespace {

constexpr int Margin = 4;
constexpr int Gap = 8;

QColor mix(const QColor &a, const QColor &b, double share)
{
    return QColor::fromRgbF(float(a.redF() * (1 - share) + b.redF() * share),
                            float(a.greenF() * (1 - share) + b.greenF() * share),
                            float(a.blueF() * (1 - share) + b.blueF() * share));
}

QColor textOn(const QColor &background)
{
    return background.lightnessF() > 0.55 ? QColor(20, 20, 20) : QColor(250, 250, 250);
}

QString sizeText(qint64 value)
{
    const QString units[] = {QStringLiteral("Б"), QStringLiteral("КиБ"), QStringLiteral("МиБ"), QStringLiteral("ГиБ"),
                             QStringLiteral("ТиБ")};
    double size = double(std::max<qint64>(value, 0));
    int unit = 0;
    while (size >= 1024 && unit < 4) {
        size /= 1024;
        ++unit;
    }
    const QString number = unit == 0 ? QString::number(qint64(size)) : QLocale().toString(size, 'f', 1);
    return number + QLatin1Char(' ') + units[unit];
}

qint64 alignUp(qint64 value, qint64 align)
{
    return (value + align - 1) / align * align;
}

qint64 alignDown(qint64 value, qint64 align)
{
    return value / align * align;
}

qint64 alignNear(qint64 value, qint64 align)
{
    return (value + align / 2) / align * align;
}

} // namespace

PartitionBarWidget::PartitionBarWidget(QWidget *parent) : QWidget(parent)
{
    setMouseTracking(true);
    setFocusPolicy(Qt::ClickFocus);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
}

void PartitionBarWidget::setDisks(const QList<PartitionDisk> &disks)
{
    // Новая разметка (ответ ядра) во время перетаскивания: прежние пределы больше не верны.
    cancelDrag();
    m_disks = disks;
    updateGeometry();
    update();
}

void PartitionBarWidget::setPlaceholder(const QString &text)
{
    m_placeholder = text;
    update();
}

void PartitionBarWidget::setInteractive(bool interactive)
{
    m_interactive = interactive;
    if (!interactive) {
        cancelDrag();
        unsetCursor();
    }
}

QPoint PartitionBarWidget::edgePoint(int disk, int segment, bool left) const
{
    const QRect rect = segmentRect(disk, segment);
    if (rect.isNull())
        return {};
    return QPoint(left ? rect.left() + 1 : rect.left() + rect.width() - 2, rect.center().y());
}

QColor PartitionBarWidget::fsColor(const QString &fstype)
{
    const QString fs = fstype.toLower();
    if (fs.startsWith(QLatin1String("ext")))
        return QColor(0x3b, 0x82, 0xc4);
    if (fs == QLatin1String("btrfs"))
        return QColor(0x2a, 0xa1, 0x98);
    if (fs == QLatin1String("xfs"))
        return QColor(0x8e, 0x6b, 0xbf);
    if (fs == QLatin1String("vfat") || fs.startsWith(QLatin1String("fat")))
        return QColor(0xc9, 0xa2, 0x27);
    if (fs == QLatin1String("swap"))
        return QColor(0xc0, 0x50, 0x4d);
    if (fs == QLatin1String("ntfs"))
        return QColor(0x60, 0x7d, 0x8b);
    return QColor(0x9e, 0x9e, 0x9e);
}

QList<int> PartitionBarWidget::segmentWidths(const QList<PartitionSegment> &segments, int width)
{
    QList<int> widths;
    if (segments.isEmpty() || width <= 0)
        return widths;
    double total = 0;
    for (const PartitionSegment &segment : segments)
        total += double(std::max<qint64>(segment.size, 1));
    int sum = 0;
    for (const PartitionSegment &segment : segments) {
        const int value = std::max(MinWidth, int(std::lround(width * double(std::max<qint64>(segment.size, 1)) / total)));
        widths.append(value);
        sum += value;
    }
    // Узкие отрезки расширены до MinWidth: лишнее забирается у широких пропорционально.
    int excess = sum - width;
    if (excess > 0) {
        int wide = 0;
        for (int value : std::as_const(widths))
            wide += value > MinWidth ? value - MinWidth : 0;
        if (wide > 0) {
            for (int &value : widths) {
                if (value > MinWidth)
                    value -= int(std::floor(double(excess) * (value - MinWidth) / wide));
            }
        }
    }
    sum = 0;
    for (int value : std::as_const(widths))
        sum += value;
    // Остаток округления - последнему отрезку.
    widths.last() = std::max(1, widths.last() + width - sum);
    return widths;
}

int PartitionBarWidget::rowHeight() const
{
    return fontMetrics().height() + 4 + BarHeight + Gap;
}

QRect PartitionBarWidget::barRect(int disk) const
{
    return QRect(Margin, Margin + disk * rowHeight() + fontMetrics().height() + 4, std::max(1, width() - 2 * Margin), BarHeight);
}

QRect PartitionBarWidget::segmentRect(int disk, int segment) const
{
    if (disk < 0 || disk >= m_disks.size())
        return {};
    const QRect bar = barRect(disk);
    const QList<int> widths = segmentWidths(m_disks.at(disk).segments, bar.width());
    if (segment < 0 || segment >= widths.size())
        return {};
    int x = bar.left();
    for (int i = 0; i < segment; ++i)
        x += widths.at(i);
    return QRect(x, bar.top(), widths.at(segment), bar.height());
}

QString PartitionBarWidget::keyAt(const QPoint &pos) const
{
    for (int disk = 0; disk < m_disks.size(); ++disk) {
        for (int segment = 0; segment < m_disks.at(disk).segments.size(); ++segment) {
            if (segmentRect(disk, segment).contains(pos))
                return m_disks.at(disk).segments.at(segment).key;
        }
    }
    return {};
}

QSize PartitionBarWidget::sizeHint() const
{
    const int rows = std::max<int>(1, int(m_disks.size()));
    return QSize(480, 2 * Margin + rows * rowHeight() - Gap);
}

QSize PartitionBarWidget::minimumSizeHint() const
{
    return QSize(160, sizeHint().height());
}

void PartitionBarWidget::paintSegment(QPainter &painter, const QRect &rect, const PartitionSegment &segment) const
{
    const QColor base = palette().color(QPalette::Base);
    const QColor text = palette().color(QPalette::Text);
    QColor fill;
    switch (segment.kind) {
    case PartitionSegment::Free:
    case PartitionSegment::Released:
        fill = mix(base, text, 0.08);
        break;
    case PartitionSegment::Created:
        fill = mix(QColor(0x3c, 0xb3, 0x71), base, 0.15);
        break;
    case PartitionSegment::Partition:
        fill = mix(fsColor(segment.fstype), base, segment.unavailable ? 0.55 : 0.2);
        break;
    }
    painter.fillRect(rect, fill);
    if (segment.kind == PartitionSegment::Partition && segment.used >= 0 && segment.size > 0) {
        // Занятая часть - темнее, слева.
        QRect used = rect;
        used.setWidth(int(rect.width() * std::clamp(double(segment.used) / segment.size, 0.0, 1.0)));
        painter.fillRect(used, fill.darker(135));
    }
    if (segment.unavailable)
        painter.fillRect(rect, QBrush(mix(text, fill, 0.4), Qt::BDiagPattern));
    if (segment.kind == PartitionSegment::Released)
        painter.fillRect(rect, QBrush(QColor(0x3c, 0xb3, 0x71), Qt::BDiagPattern));
    painter.setPen(mix(text, base, 0.55));
    painter.setBrush(Qt::NoBrush);
    painter.drawRect(rect.adjusted(0, 0, -1, -1));
    if (segment.replaced) {
        painter.setPen(QPen(QColor(0xd9, 0x30, 0x25), 2));
        painter.drawRect(rect.adjusted(1, 1, -1, -1));
    }
    if (segment.selected) {
        painter.setPen(QPen(palette().color(QPalette::Highlight), 3));
        painter.drawRect(rect.adjusted(1, 1, -2, -2));
    }
    const QRect label = rect.adjusted(4, 0, -4, 0);
    if (label.width() > fontMetrics().averageCharWidth() * 3 && !segment.text.isEmpty()) {
        painter.setPen(textOn(segment.kind == PartitionSegment::Partition && segment.used >= 0 ? fill.darker(118) : fill));
        painter.drawText(label, Qt::AlignVCenter | Qt::AlignLeft,
                         fontMetrics().elidedText(segment.text, Qt::ElideRight, label.width()));
    }
}

void PartitionBarWidget::paintEvent(QPaintEvent *)
{
    QPainter painter(this);
    if (m_disks.isEmpty()) {
        painter.setPen(palette().color(QPalette::PlaceholderText));
        painter.drawText(rect().adjusted(Margin, 0, -Margin, 0), Qt::AlignVCenter | Qt::AlignLeft | Qt::TextWordWrap,
                         m_placeholder);
        return;
    }
    for (int disk = 0; disk < m_disks.size(); ++disk) {
        const PartitionDisk &item = m_disks.at(disk);
        const QRect bar = barRect(disk);
        painter.setPen(palette().color(QPalette::WindowText));
        painter.drawText(QRect(Margin, bar.top() - fontMetrics().height() - 3, bar.width(), fontMetrics().height()),
                         Qt::AlignLeft | Qt::AlignVCenter, fontMetrics().elidedText(item.title, Qt::ElideRight, bar.width()));
        for (int segment = 0; segment < item.segments.size(); ++segment)
            paintSegment(painter, segmentRect(disk, segment), item.segments.at(segment));
    }
    if (isDragging() && m_drag.moved) {
        // Место раздела (сам раздел и свободное рядом) рисуется заново: свободное, а поверх - раздел
        // на новом месте.
        const QRect bar = barRect(m_drag.disk);
        const int left = int(std::floor(m_drag.anchors.constFirst().first));
        const int right = int(std::ceil(m_drag.anchors.constLast().first));
        PartitionSegment free;
        free.kind = PartitionSegment::Free;
        paintSegment(painter, QRect(left, bar.top(), std::max(1, right - left), bar.height()), free);
        PartitionSegment moved = m_disks.at(m_drag.disk).segments.at(m_drag.segment);
        moved.start = m_drag.newStart;
        moved.size = m_drag.newSize;
        moved.selected = true;
        moved.text = sizeText(m_drag.newSize);
        const double from = dragX(m_drag.newStart);
        const double to = dragX(m_drag.newStart + m_drag.newSize);
        paintSegment(painter, QRect(int(std::lround(from)), bar.top(), std::max(2, int(std::lround(to - from))), bar.height()),
                     moved);
    }
}

bool PartitionBarWidget::edgeAt(const QPoint &pos, int *diskOut, int *segmentOut, bool *leftOut) const
{
    if (!m_interactive)
        return false;
    // Сначала край, у которого точка внутри отрезка (граница двух разделов принадлежит тому, на чьей
    // стороне точка), затем - рядом снаружи.
    for (int pass = 0; pass < 2; ++pass) {
        for (int disk = 0; disk < m_disks.size(); ++disk) {
            const QRect bar = barRect(disk);
            if (pos.y() < bar.top() || pos.y() > bar.bottom())
                continue;
            const QList<PartitionSegment> &segments = m_disks.at(disk).segments;
            for (int segment = 0; segment < segments.size(); ++segment) {
                const PartitionSegment &item = segments.at(segment);
                if (!item.resizable)
                    continue;
                const QRect rect = segmentRect(disk, segment);
                const int x = pos.x();
                const int begin = rect.left();
                const int end = rect.left() + rect.width();
                const bool canRight = item.minSize < item.maxSize;
                const bool canLeft = item.movable;
                bool nearLeft = false;
                bool nearRight = false;
                if (pass == 0) {
                    nearLeft = canLeft && x >= begin && x < begin + Grip;
                    nearRight = canRight && x < end && x >= end - Grip;
                    if (nearLeft && nearRight) {
                        // Узкий отрезок: ближняя половина.
                        nearLeft = x < begin + rect.width() / 2;
                        nearRight = !nearLeft;
                    }
                } else {
                    nearLeft = canLeft && x < begin && x >= begin - Grip;
                    nearRight = canRight && x >= end && x <= end + Grip;
                }
                if (nearLeft || nearRight) {
                    *diskOut = disk;
                    *segmentOut = segment;
                    *leftOut = nearLeft;
                    return true;
                }
            }
        }
    }
    return false;
}

double PartitionBarWidget::byteX(int disk, qint64 byte) const
{
    const QList<PartitionSegment> &segments = m_disks.at(disk).segments;
    for (int segment = 0; segment < segments.size(); ++segment) {
        const PartitionSegment &item = segments.at(segment);
        if (byte >= item.start && byte <= item.start + item.size) {
            const QRect rect = segmentRect(disk, segment);
            return rect.left() + (item.size > 0 ? double(byte - item.start) / double(item.size) * rect.width() : 0.0);
        }
    }
    for (int segment = 0; segment < segments.size(); ++segment) {
        if (byte < segments.at(segment).start)
            return segmentRect(disk, segment).left();
    }
    const QRect bar = barRect(disk);
    return bar.left() + bar.width();
}

qint64 PartitionBarWidget::dragByte(double x) const
{
    const auto &points = m_drag.anchors;
    if (points.isEmpty())
        return 0;
    if (x <= points.constFirst().first)
        return points.constFirst().second;
    for (int i = 1; i < points.size(); ++i) {
        const auto &[x1, b1] = points.at(i);
        if (x > x1)
            continue;
        const auto &[x0, b0] = points.at(i - 1);
        if (x1 - x0 < 0.5)
            return b1;
        return b0 + qint64(std::llround((x - x0) / (x1 - x0) * double(b1 - b0)));
    }
    return points.constLast().second;
}

double PartitionBarWidget::dragX(qint64 byte) const
{
    const auto &points = m_drag.anchors;
    if (points.isEmpty())
        return 0;
    if (byte <= points.constFirst().second)
        return points.constFirst().first;
    for (int i = 1; i < points.size(); ++i) {
        const auto &[x1, b1] = points.at(i);
        if (byte > b1)
            continue;
        const auto &[x0, b0] = points.at(i - 1);
        if (b1 == b0)
            return x1;
        return x0 + double(byte - b0) / double(b1 - b0) * (x1 - x0);
    }
    return points.constLast().first;
}

void PartitionBarWidget::dragTo(double x)
{
    const PartitionSegment &item = m_disks.at(m_drag.disk).segments.at(m_drag.segment);
    const qint64 start = m_drag.start;
    const qint64 end = m_drag.start + m_drag.size;
    const qint64 byte = dragByte(x);
    qint64 newStart = start;
    qint64 newSize = m_drag.size;
    if (!m_drag.left) {
        // Правый край: конец кратен 1 МиБ или совпадает с концом свободного места.
        const qint64 high = std::min(item.maxEnd, start + item.maxSize);
        const qint64 low = start + item.minSize;
        qint64 newEnd = alignNear(byte, Align);
        if (newEnd >= high || high - byte < Align / 2)
            newEnd = high;
        if (newEnd < low)
            newEnd = std::min(alignUp(low, Align), high);
        newSize = newEnd - start;
    } else {
        // Левый край: начало кратно 1 МиБ, конец на месте, пока размер в пределах; иначе раздел
        // передвигается целиком.
        newStart = std::max(alignNear(byte, Align), alignUp(item.minStart, Align));
        newSize = std::clamp(end - newStart, item.minSize, std::max(item.minSize, item.maxSize));
        if (newSize != end - newStart && newSize != m_drag.size) {
            const qint64 aligned = alignUp(newStart + newSize, Align) - newStart;
            newSize = aligned <= item.maxSize ? aligned : alignDown(newStart + item.maxSize, Align) - newStart;
        }
        if (newStart + newSize > item.maxEnd)
            newStart = alignDown(item.maxEnd - newSize, Align);
    }
    if (newStart != m_drag.newStart || newSize != m_drag.newSize) {
        m_drag.newStart = newStart;
        m_drag.newSize = newSize;
        update();
    }
}

QString PartitionBarWidget::dragText() const
{
    const PartitionSegment &item = m_disks.at(m_drag.disk).segments.at(m_drag.segment);
    QStringList lines{QStringLiteral("Размер: %1 (было %2)").arg(sizeText(m_drag.newSize), sizeText(m_drag.size))};
    if (item.movable)
        lines.append(QStringLiteral("Свободно перед: %1").arg(sizeText(m_drag.newStart - item.minStart)));
    lines.append(QStringLiteral("Свободно после: %1").arg(sizeText(item.maxEnd - m_drag.newStart - m_drag.newSize)));
    return lines.join(QLatin1Char('\n'));
}

void PartitionBarWidget::cancelDrag()
{
    if (!isDragging())
        return;
    m_drag = Drag();
    QToolTip::hideText();
    update();
}

void PartitionBarWidget::mousePressEvent(QMouseEvent *event)
{
    const QPoint pos = event->position().toPoint();
    int disk = -1;
    int segment = -1;
    bool left = false;
    if (event->button() == Qt::LeftButton && edgeAt(pos, &disk, &segment, &left)) {
        // Раздел выбирается (окно может перестроить полосы), затем начинается перетаскивание края.
        const QString key = m_disks.at(disk).segments.at(segment).key;
        emit segmentClicked(key);
        disk = -1;
        for (int d = 0; d < m_disks.size() && disk < 0; ++d) {
            for (int s = 0; s < m_disks.at(d).segments.size(); ++s) {
                if (m_disks.at(d).segments.at(s).key == key && m_disks.at(d).segments.at(s).resizable) {
                    disk = d;
                    segment = s;
                    break;
                }
            }
        }
        if (disk < 0)
            return;
        const PartitionSegment &item = m_disks.at(disk).segments.at(segment);
        const QRect rect = segmentRect(disk, segment);
        const double begin = rect.left();
        const double end = rect.left() + rect.width();
        m_drag = Drag();
        m_drag.disk = disk;
        m_drag.segment = segment;
        m_drag.left = left;
        m_drag.pressX = event->position().x();
        m_drag.start = m_drag.newStart = item.start;
        m_drag.size = m_drag.newSize = item.size;
        const qint64 low = std::min(item.minStart, item.start);
        const qint64 high = std::max(item.maxEnd, item.start + item.size);
        m_drag.anchors = {{std::min(byteX(disk, low), begin), low}, {begin, item.start},
                          {end, item.start + item.size}, {std::max(byteX(disk, high), end), high}};
        event->accept();
        return;
    }
    const QString key = keyAt(pos);
    if (!key.isEmpty())
        emit segmentClicked(key);
    QWidget::mousePressEvent(event);
}

void PartitionBarWidget::mouseMoveEvent(QMouseEvent *event)
{
    if (isDragging()) {
        const double x = event->position().x();
        if (!m_drag.moved && std::abs(x - m_drag.pressX) < 3)
            return;
        m_drag.moved = true;
        dragTo(x);
        QToolTip::showText(event->globalPosition().toPoint(), dragText(), this);
        return;
    }
    int disk = -1;
    int segment = -1;
    bool left = false;
    if (edgeAt(event->position().toPoint(), &disk, &segment, &left))
        setCursor(Qt::SizeHorCursor);
    else
        unsetCursor();
    QWidget::mouseMoveEvent(event);
}

void PartitionBarWidget::mouseReleaseEvent(QMouseEvent *event)
{
    if (!isDragging() || event->button() != Qt::LeftButton) {
        QWidget::mouseReleaseEvent(event);
        return;
    }
    const Drag drag = m_drag;
    const QString key = m_disks.at(drag.disk).segments.at(drag.segment).key;
    cancelDrag();
    if (drag.moved && (drag.newStart != drag.start || drag.newSize != drag.size))
        emit segmentResized(key, drag.newStart, drag.newSize);
}

void PartitionBarWidget::keyPressEvent(QKeyEvent *event)
{
    if (isDragging() && event->key() == Qt::Key_Escape) {
        cancelDrag();
        event->accept();
        return;
    }
    QWidget::keyPressEvent(event);
}

void PartitionBarWidget::leaveEvent(QEvent *event)
{
    if (!isDragging())
        unsetCursor();
    QWidget::leaveEvent(event);
}

bool PartitionBarWidget::event(QEvent *event)
{
    if (event->type() == QEvent::ToolTip && isDragging())
        return true;
    if (event->type() == QEvent::ToolTip) {
        auto *help = static_cast<QHelpEvent *>(event);
        for (int disk = 0; disk < m_disks.size(); ++disk) {
            for (int segment = 0; segment < m_disks.at(disk).segments.size(); ++segment) {
                if (segmentRect(disk, segment).contains(help->pos())) {
                    QToolTip::showText(help->globalPos(), m_disks.at(disk).segments.at(segment).toolTip, this);
                    return true;
                }
            }
        }
        QToolTip::hideText();
        event->ignore();
        return true;
    }
    return QWidget::event(event);
}


// --- Размер и место ------------------------------------------------------------------------------

PartitionRangeWidget::PartitionRangeWidget(QWidget *parent) : QWidget(parent)
{
    setMouseTracking(true);
    setFocusPolicy(Qt::StrongFocus);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
}

void PartitionRangeWidget::setLimits(qint64 total, qint64 minSize, qint64 maxSize, bool movable)
{
    m_total = std::max<qint64>(1, total);
    m_minSize = std::clamp<qint64>(minSize, 1, m_total);
    m_maxSize = std::clamp<qint64>(maxSize, m_minSize, m_total);
    m_movable = movable;
    update();
}

void PartitionRangeWidget::setRange(qint64 before, qint64 size, qint64 sizeBytes)
{
    m_before = std::clamp<qint64>(before, 0, m_total);
    m_size = std::clamp<qint64>(size, 0, m_total - m_before);
    m_sizeBytes = sizeBytes;
    update();
}

void PartitionRangeWidget::setPartition(const QString &fstype, qint64 usedBytes, bool created)
{
    m_fstype = fstype;
    m_usedBytes = usedBytes;
    m_created = created;
    update();
}

QString PartitionRangeWidget::usageText() const
{
    if (m_created)
        return {};
    if (m_usedBytes < 0 || m_sizeBytes <= 0)
        return QStringLiteral("Нет данных о занятом месте");
    const double percent = 100.0 * m_usedBytes / m_sizeBytes;
    const QString share = percent > 0 && percent < 0.1 ? QStringLiteral("< 0,1") : QLocale().toString(percent, 'f', 1);
    return QStringLiteral("Занято %1 из %2 (%3 %)").arg(sizeText(m_usedBytes), sizeText(m_sizeBytes), share);
}

QSize PartitionRangeWidget::sizeHint() const
{
    return QSize(460, PartitionBarWidget::BarHeight + 22 + fontMetrics().height());
}

QSize PartitionRangeWidget::minimumSizeHint() const
{
    return QSize(240, sizeHint().height());
}

QRect PartitionRangeWidget::barRect() const
{
    return QRect(Grip + 2, 6, std::max(1, width() - 2 * (Grip + 2)), PartitionBarWidget::BarHeight + 8);
}

double PartitionRangeWidget::xOf(qint64 mib) const
{
    const QRect bar = barRect();
    return bar.left() + double(mib) / double(m_total) * bar.width();
}

qint64 PartitionRangeWidget::mibAt(double x) const
{
    const QRect bar = barRect();
    return qint64(std::llround((x - bar.left()) / std::max(1, bar.width()) * double(m_total)));
}

QRect PartitionRangeWidget::partitionRect() const
{
    const QRect bar = barRect();
    const int left = int(std::lround(xOf(m_before)));
    const int right = int(std::lround(xOf(m_before + m_size)));
    return QRect(left, bar.top(), std::max(3, right - left), bar.height());
}

PartitionRangeWidget::Part PartitionRangeWidget::partAt(const QPoint &pos) const
{
    const QRect rect = partitionRect();
    if (pos.y() < rect.top() - 2 || pos.y() > rect.bottom() + 2)
        return None;
    const bool canResize = m_minSize < m_maxSize || m_movable;
    const int x = pos.x();
    const int left = rect.left();
    const int right = rect.left() + rect.width();
    const bool nearLeft = m_movable && std::abs(x - left) <= Grip;
    const bool nearRight = canResize && m_minSize < m_maxSize && std::abs(x - right) <= Grip;
    if (nearLeft && nearRight)
        return x < (left + right) / 2 ? LeftEdge : RightEdge;
    if (nearRight)
        return RightEdge;
    if (nearLeft)
        return LeftEdge;
    if (m_movable && x > left && x < right)
        return Body;
    return None;
}

void PartitionRangeWidget::apply(qint64 before, qint64 size)
{
    size = std::clamp(size, m_minSize, m_maxSize);
    before = std::clamp<qint64>(before, 0, std::max<qint64>(0, m_total - size));
    if (before + size > m_total)
        size = m_total - before;
    if (before == m_before && size == m_size)
        return;
    setRange(before, size, size * PartitionBarWidget::Align);
    emit rangeChanged(m_before, m_size);
}

void PartitionRangeWidget::paintEvent(QPaintEvent *)
{
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing, false);
    const QColor base = palette().color(QPalette::Base);
    const QColor text = palette().color(QPalette::Text);
    const QColor highlight = palette().color(QPalette::Highlight);
    const QRect bar = barRect();
    // Доступное место - свободное, раздел - цветом ФС, занятое - темнее.
    painter.fillRect(bar, mix(base, text, 0.08));
    painter.setPen(mix(text, base, 0.55));
    painter.drawRect(bar.adjusted(0, 0, -1, -1));
    const QRect rect = partitionRect();
    const bool known = !m_created && m_usedBytes >= 0 && m_sizeBytes > 0;
    const QColor color = PartitionBarWidget::fsColor(m_fstype);
    const QColor fill = m_created ? mix(QColor(0x3c, 0xb3, 0x71), base, 0.15)
                                  : mix(color, base, known ? 0.65 : 0.2);
    painter.fillRect(rect, fill);
    QRect labelArea = rect;
    QColor labelBackground = fill;
    if (known) {
        const double share = std::clamp(double(m_usedBytes) / m_sizeBytes, 0.0, 1.0);
        const int width = qRound(rect.width() * share);
        const QColor occupied = color.darker(125);
        painter.fillRect(rect.left(), rect.top(), width, rect.height(), occupied);
        // Подпись целиком на одном фоне, даже если граница проходит через середину.
        if (width > rect.width() / 2) {
            labelArea.setWidth(width);
            labelBackground = occupied;
        } else {
            labelArea.setLeft(rect.left() + width);
        }
    }
    painter.setPen(QPen(highlight, hasFocus() ? 2 : 1));
    painter.drawRect(rect.adjusted(0, 0, -1, -1));
    // Ручки краёв: те, что тянутся.
    const auto handle = [&](int x, bool active) {
        const QRect grip(x - 3, rect.top() + rect.height() / 4, 6, rect.height() / 2);
        painter.fillRect(grip, active ? highlight : mix(text, base, 0.6));
        painter.setPen(palette().color(QPalette::HighlightedText));
        painter.drawLine(grip.center().x(), grip.top() + 3, grip.center().x(), grip.bottom() - 3);
    };
    if (m_movable)
        handle(rect.left(), m_drag == LeftEdge);
    if (m_minSize < m_maxSize)
        handle(rect.left() + rect.width() - 1, m_drag == RightEdge);
    const QString label = sizeText(m_sizeBytes);
    const QRect inner = labelArea.adjusted(6, 0, -6, 0);
    if (inner.width() > fontMetrics().horizontalAdvance(label)) {
        painter.setPen(textOn(labelBackground));
        painter.drawText(inner, Qt::AlignCenter, label);
    }
    // Подписи места до и после раздела.
    painter.setPen(palette().color(QPalette::WindowText));
    const QRect captions(bar.left(), bar.bottom() + 4, bar.width(), fontMetrics().height());
    painter.drawText(captions, Qt::AlignLeft | Qt::AlignVCenter,
                     QStringLiteral("перед: %1").arg(sizeText(m_before * PartitionBarWidget::Align)));
    painter.drawText(captions, Qt::AlignRight | Qt::AlignVCenter,
                     QStringLiteral("после: %1").arg(sizeText((m_total - m_before - m_size) * PartitionBarWidget::Align)));
}

void PartitionRangeWidget::mousePressEvent(QMouseEvent *event)
{
    if (event->button() != Qt::LeftButton) {
        QWidget::mousePressEvent(event);
        return;
    }
    m_drag = partAt(event->position().toPoint());
    m_pressBefore = m_before;
    m_pressSize = m_size;
    m_pressMib = mibAt(event->position().x());
    update();
}

void PartitionRangeWidget::mouseMoveEvent(QMouseEvent *event)
{
    const double x = event->position().x();
    if (m_drag == None) {
        switch (partAt(event->position().toPoint())) {
        case LeftEdge:
        case RightEdge:
            setCursor(Qt::SizeHorCursor);
            break;
        case Body:
            setCursor(Qt::OpenHandCursor);
            break;
        case None:
            unsetCursor();
            break;
        }
        return;
    }
    const qint64 mib = mibAt(x);
    const qint64 end = m_pressBefore + m_pressSize;
    if (m_drag == RightEdge) {
        apply(m_pressBefore, std::min(mib, m_total) - m_pressBefore);
    } else if (m_drag == LeftEdge) {
        // Конец на месте, пока размер в пределах; иначе раздел передвигается.
        const qint64 before = std::clamp<qint64>(mib, 0, std::max<qint64>(0, end - m_minSize));
        const qint64 size = std::clamp(end - before, m_minSize, m_maxSize);
        apply(end - size < before ? before : end - size, size);
    } else {
        setCursor(Qt::ClosedHandCursor);
        apply(m_pressBefore + mib - m_pressMib, m_pressSize);
    }
    QToolTip::showText(event->globalPosition().toPoint(),
                       QStringLiteral("Размер: %1\nСвободно перед: %2\nСвободно после: %3")
                           .arg(sizeText(m_sizeBytes), sizeText(m_before * PartitionBarWidget::Align),
                                sizeText((m_total - m_before - m_size) * PartitionBarWidget::Align)),
                       this);
}

void PartitionRangeWidget::mouseReleaseEvent(QMouseEvent *event)
{
    if (m_drag != None) {
        m_drag = None;
        QToolTip::hideText();
        unsetCursor();
        update();
    }
    QWidget::mouseReleaseEvent(event);
}

void PartitionRangeWidget::keyPressEvent(QKeyEvent *event)
{
    const qint64 step = (event->modifiers() & Qt::ShiftModifier) ? 1024 : 1;
    if (event->key() == Qt::Key_Right && m_minSize < m_maxSize) {
        apply(m_before, m_size + step);
    } else if (event->key() == Qt::Key_Left && m_minSize < m_maxSize) {
        apply(m_before, m_size - step);
    } else if (event->key() == Qt::Key_Escape && m_drag != None) {
        m_drag = None;
        apply(m_pressBefore, m_pressSize);
    } else {
        QWidget::keyPressEvent(event);
        return;
    }
    event->accept();
}

void PartitionRangeWidget::leaveEvent(QEvent *event)
{
    if (m_drag == None)
        unsetCursor();
    QWidget::leaveEvent(event);
}

} // namespace dno
