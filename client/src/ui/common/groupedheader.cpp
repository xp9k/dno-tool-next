#include "ui/common/groupedheader.h"
#include <QAbstractItemView>
#include <QHelpEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QStyleOption>
#include <QToolTip>

#include <algorithm>
#include <climits>

namespace dno {

GroupedHeaderView::GroupedHeaderView(Qt::Orientation orientation, QWidget *parent) : QHeaderView(orientation, parent)
{
    setDefaultAlignment(Qt::AlignCenter);
    setSectionsClickable(true);
    setSectionsMovable(false);
}

void GroupedHeaderView::setGroupedHeaders(const QList<Group> &groups)
{
    m_groups = groups;
    viewport()->update();
    updateGeometry();
    // Высоту заголовка таблица пересчитывает в updateGeometries.
    if (auto *view = qobject_cast<QAbstractItemView *>(parentWidget()))
        QMetaObject::invokeMethod(view, "updateGeometries");
}

int GroupedHeaderView::groupHeight() const
{
    return m_groups.isEmpty() ? 0 : GroupHeight;
}

bool GroupedHeaderView::inGroup(int logical) const
{
    return std::any_of(m_groups.begin(), m_groups.end(), [logical](const Group &g) { return g.columns.contains(logical); });
}

QRect GroupedHeaderView::groupRect(int index) const
{
    int left = INT_MAX;
    int right = INT_MIN;
    for (int column : m_groups[index].columns) {
        if (isSectionHidden(column))
            continue;
        left = std::min(left, sectionViewportPosition(column));
        right = std::max(right, sectionViewportPosition(column) + sectionSize(column));
    }
    if (left == INT_MAX)
        return {};
    return QRect(left, 0, right - left, groupHeight());
}

int GroupedHeaderView::groupAt(const QPoint &pos) const
{
    if (m_groups.isEmpty() || pos.y() >= groupHeight())
        return -1;
    for (int index = 0; index < m_groups.size(); ++index) {
        if (groupRect(index).contains(pos))
            return index;
    }
    return -1;
}

int GroupedHeaderView::groupMinimumWidth(const QString &label, bool collapsible) const
{
    QFont bold = font();
    bold.setBold(true);
    const int width = QFontMetrics(bold).horizontalAdvance(label) + 12;
    return width + (collapsible ? ArrowSize + 6 : 0);
}

void GroupedHeaderView::mousePressEvent(QMouseEvent *event)
{
    const int index = groupAt(event->position().toPoint());
    if (index >= 0 && event->button() == Qt::LeftButton) {
        // Щелчок по группе не выделяет колонки таблицы.
        event->accept();
        emit groupClicked(index);
        return;
    }
    QHeaderView::mousePressEvent(event);
}

void GroupedHeaderView::mouseDoubleClickEvent(QMouseEvent *event)
{
    // Второй щелчок двойного клика тоже переключает группу.
    if (groupAt(event->position().toPoint()) >= 0) {
        mousePressEvent(event);
        return;
    }
    QHeaderView::mouseDoubleClickEvent(event);
}

bool GroupedHeaderView::viewportEvent(QEvent *event)
{
    if (event->type() == QEvent::ToolTip) {
        auto *help = static_cast<QHelpEvent *>(event);
        const int index = groupAt(help->pos());
        if (index >= 0 && !m_groups[index].tooltip.isEmpty()) {
            QToolTip::showText(help->globalPos(), m_groups[index].tooltip, this);
            return true;
        }
    }
    return QHeaderView::viewportEvent(event);
}

QSize GroupedHeaderView::sizeHint() const
{
    const QSize base = QHeaderView::sizeHint();
    return QSize(base.width(), base.height() + groupHeight() + BottomMargin);
}

QSize GroupedHeaderView::sectionSizeFromContents(int logicalIndex) const
{
    const QSize base = QHeaderView::sectionSizeFromContents(logicalIndex);
    if (m_groups.isEmpty())
        return base;
    return QSize(base.width(), groupHeight() + base.height() + BottomMargin);
}

void GroupedHeaderView::paintEvent(QPaintEvent *event)
{
    if (m_groups.isEmpty()) {
        QHeaderView::paintEvent(event);
        return;
    }
    QPainter painter(viewport());
    painter.setRenderHint(QPainter::Antialiasing, false);
    const int gh = groupHeight();
    const int bottomHeight = height() - gh - BottomMargin;
    // 1. Верхняя полоса - группы
    for (int index = 0; index < m_groups.size(); ++index) {
        const QRect rect = groupRect(index);
        if (!rect.isEmpty())
            drawGroupCell(painter, rect, m_groups[index]);
    }
    // 2. Колонки вне групп - на полную высоту
    for (int logical = 0; logical < count(); ++logical) {
        if (inGroup(logical) || isSectionHidden(logical))
            continue;
        drawSectionCell(painter, QRect(sectionViewportPosition(logical), 0, sectionSize(logical), height() - BottomMargin),
                        logical, true);
    }
    // 3. Колонки групп - подзаголовки в нижней полосе
    for (int logical = 0; logical < count(); ++logical) {
        if (!inGroup(logical) || isSectionHidden(logical))
            continue;
        drawSectionCell(painter, QRect(sectionViewportPosition(logical), gh, sectionSize(logical), bottomHeight), logical,
                        false);
    }
}

void GroupedHeaderView::drawGroupCell(QPainter &painter, const QRect &rect, const Group &group) const
{
    const QPalette pal = palette();
    painter.fillRect(rect, pal.button().color());
    painter.setPen(QPen(QColor(200, 200, 200), 1));
    painter.drawRect(rect.adjusted(0, 0, -1, -1));
    QFont bold = font();
    bold.setBold(true);
    painter.setFont(bold);
    const QColor textColor = pal.buttonText().color();
    painter.setPen(textColor);
    if (group.collapsed < 0) {
        painter.drawText(rect, Qt::AlignCenter, group.label);
        return;
    }
    // Стрелка слева от подписи: вправо - свёрнута, вниз - развёрнута.
    const int width = painter.fontMetrics().horizontalAdvance(group.label) + ArrowSize + 4;
    const int left = rect.left() + std::max(2, (rect.width() - width) / 2);
    QStyleOption arrow;
    arrow.initFrom(this);
    arrow.rect = QRect(left, rect.top() + (rect.height() - ArrowSize) / 2, ArrowSize, ArrowSize);
    arrow.palette = pal;
    style()->drawPrimitive(group.collapsed ? QStyle::PE_IndicatorArrowRight : QStyle::PE_IndicatorArrowDown, &arrow,
                           &painter, this);
    painter.setPen(textColor);
    painter.drawText(QRect(left + ArrowSize + 4, rect.top(), rect.right() - left - ArrowSize - 3, rect.height()),
                     Qt::AlignVCenter | Qt::AlignLeft, group.label);
}

void GroupedHeaderView::drawSectionCell(QPainter &painter, const QRect &rect, int logical, bool fullHeight) const
{
    const QPalette pal = palette();
    painter.fillRect(rect, pal.window().color());
    painter.setPen(QPen(QColor(220, 220, 220), 1));
    painter.drawRect(rect.adjusted(0, 0, -1, -1));
    const QString text = model() ? model()->headerData(logical, orientation(), Qt::DisplayRole).toString() : QString();
    painter.setPen(pal.windowText().color());
    QFont cellFont = font();
    if (!fullHeight)
        cellFont.setBold(false);
    painter.setFont(cellFont);
    painter.drawText(rect, Qt::AlignCenter, text);
}

} // namespace dno
