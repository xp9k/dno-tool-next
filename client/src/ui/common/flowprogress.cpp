#include "ui/common/flowprogress.h"

#include <QPainter>
#include <QPainterPath>
#include <QStyle>
#include <QStyleOptionProgressBar>
#include <QTimer>

#include <algorithm>

namespace dno {

void paintFlowStripes(QPainter *painter, const QRectF &area, int phase, const QColor &color)
{
    if (area.width() <= 0 || area.height() <= 0)
        return;
    painter->save();
    painter->setClipRect(area, Qt::IntersectClip);
    painter->setRenderHint(QPainter::Antialiasing, true);
    painter->setPen(Qt::NoPen);
    painter->setBrush(color);
    const qreal step = FlowAnimator::Period;
    const qreal width = step / 2;
    const qreal height = area.height();
    // Полоса - параллелограмм с наклоном 45 градусов; сдвиг phase двигает узор вправо.
    for (qreal x = area.left() - height - step + (phase % FlowAnimator::Period); x < area.right() + step; x += step) {
        QPainterPath path;
        path.moveTo(x, area.bottom());
        path.lineTo(x + width, area.bottom());
        path.lineTo(x + width + height, area.top());
        path.lineTo(x + height, area.top());
        path.closeSubpath();
        painter->drawPath(path);
    }
    painter->restore();
}

FlowAnimator::FlowAnimator(QObject *parent) : QObject(parent), m_timer(new QTimer(this))
{
    m_timer->setInterval(Interval);
    connect(m_timer, &QTimer::timeout, this, &FlowAnimator::advance);
}

void FlowAnimator::setActive(bool active)
{
    if (active && !m_timer->isActive())
        m_timer->start();
    else if (!active && m_timer->isActive())
        m_timer->stop();
}

bool FlowAnimator::isActive() const
{
    return m_timer->isActive();
}

void FlowAnimator::advance()
{
    m_phase = (m_phase + 1) % (Period * 64);
    emit ticked();
}

FlowProgressDelegate::FlowProgressDelegate(int role, int activeRole, FlowAnimator *animator, QObject *parent,
                                           const QMargins &padding)
    : ProgressDelegate(role, parent, padding), m_activeRole(activeRole), m_animator(animator)
{
}

void FlowProgressDelegate::paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const
{
    ProgressDelegate::paint(painter, option, index);
    const QVariant values = index.data(role());
    if (!values.isValid() || !index.data(m_activeRole).toBool() || !m_animator)
        return;
    const QPoint load = values.toPoint();
    const QRectF bar = QRectF(option.rect.marginsRemoved(padding())).adjusted(1, 1, -1, -1);
    if (load.y() <= 0) {
        QColor pale = option.palette.color(QPalette::Text);
        pale.setAlpha(36);
        paintFlowStripes(painter, bar, m_animator->phase(), pale);
        return;
    }
    QRectF filled = bar;
    filled.setWidth(bar.width() * std::clamp(double(load.x()) / load.y(), 0.0, 1.0));
    paintFlowStripes(painter, filled, m_animator->phase(), QColor(255, 255, 255, 56));
}

FlowProgressBar::FlowProgressBar(FlowAnimator *animator, QWidget *parent) : QProgressBar(parent), m_animator(animator)
{
    connect(animator, &FlowAnimator::ticked, this, [this] {
        if (m_flowing)
            update();
    });
}

void FlowProgressBar::setFlowing(bool flowing)
{
    if (m_flowing == flowing)
        return;
    m_flowing = flowing;
    update();
}

void FlowProgressBar::paintEvent(QPaintEvent *event)
{
    QProgressBar::paintEvent(event);
    if (!m_flowing || !m_animator)
        return;
    QStyleOptionProgressBar option;
    initStyleOption(&option);
    const QRectF contents = QRectF(style()->subElementRect(QStyle::SE_ProgressBarContents, &option, this)).adjusted(1, 1, -1, -1);
    QPainter painter(this);
    if (maximum() <= minimum()) {
        QColor pale = palette().color(QPalette::Text);
        pale.setAlpha(36);
        paintFlowStripes(&painter, contents, m_animator->phase(), pale);
        return;
    }
    QRectF filled = contents;
    filled.setWidth(contents.width() * std::clamp(double(value() - minimum()) / (maximum() - minimum()), 0.0, 1.0));
    paintFlowStripes(&painter, filled, m_animator->phase(), QColor(255, 255, 255, 56));
}

} // namespace dno
