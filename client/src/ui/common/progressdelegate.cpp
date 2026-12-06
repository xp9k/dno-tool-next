#include "ui/common/progressdelegate.h"

#include <QApplication>
#include <QPainter>
#include <QProgressBar>
#include <QStyle>
#include <QStyleOptionProgressBar>

#include <algorithm>

namespace dno {

ProgressDelegate::~ProgressDelegate() = default;

void ProgressDelegate::paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const
{
    const QVariant values = index.data(m_role);
    if (!values.isValid()) {
        QStyledItemDelegate::paint(painter, option, index);
        return;
    }
    // Фон строки (выделение) - как у остальных ячеек, полоса поверх.
    QStyleOptionViewItem background = option;
    initStyleOption(&background, index);
    background.text.clear();
    background.icon = QIcon();
    QStyle *style = option.widget ? option.widget->style() : QApplication::style();
    style->drawControl(QStyle::CE_ItemViewItem, &background, painter, option.widget);
    const QPoint load = values.toPoint();  // x - занято, y - всего
    QStyleOptionProgressBar progress;
    progress.rect = option.rect.marginsRemoved(m_padding);
    progress.state = (option.state & QStyle::State_Enabled) | QStyle::State_Horizontal;
    progress.minimum = 0;
    progress.maximum = std::max(1, load.y());
    progress.progress = std::clamp(load.x(), 0, progress.maximum);
    progress.text = index.data(Qt::DisplayRole).toString();
    progress.textVisible = true;
    progress.textAlignment = Qt::AlignCenter;
    if (!m_bar) {
        m_bar = std::make_unique<QProgressBar>();
        m_bar->setAttribute(Qt::WA_DontShowOnScreen);
        m_bar->ensurePolished();
    }
    m_bar->resize(progress.rect.size());
    // Цвета полосы - как у обычной полосы хода: палитра вида задаёт Highlight цветом выделения строк.
    progress.palette = m_bar->palette();
    QStyle *barStyle = m_bar->style();
    barStyle->drawControl(QStyle::CE_ProgressBar, &progress, painter, m_bar.get());
}

} // namespace dno

