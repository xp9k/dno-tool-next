#include "ui/tools/partitionbar.h"

#include <QHelpEvent>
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

} // namespace

PartitionBarWidget::PartitionBarWidget(QWidget *parent) : QWidget(parent)
{
    setMouseTracking(true);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
}

void PartitionBarWidget::setDisks(const QList<PartitionDisk> &disks)
{
    m_disks = disks;
    updateGeometry();
    update();
}

void PartitionBarWidget::setPlaceholder(const QString &text)
{
    m_placeholder = text;
    update();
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
}

void PartitionBarWidget::mousePressEvent(QMouseEvent *event)
{
    const QString key = keyAt(event->position().toPoint());
    if (!key.isEmpty())
        emit segmentClicked(key);
    QWidget::mousePressEvent(event);
}

bool PartitionBarWidget::event(QEvent *event)
{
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

} // namespace dno
