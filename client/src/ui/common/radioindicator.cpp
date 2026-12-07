#include "ui/common/radioindicator.h"

#include <QApplication>
#include <QPainter>
#include <QStyle>
#include <QStyleOptionButton>

namespace dno {

void RadioCheckDelegate::paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const
{
    QStyleOptionViewItem opt = option;
    initStyleOption(&opt, index);
    if (!(opt.features & QStyleOptionViewItem::HasCheckIndicator)) {
        QStyledItemDelegate::paint(painter, option, index);
        return;
    }
    const QWidget *widget = option.widget;
    QStyle *style = widget ? widget->style() : QApplication::style();
    const QRect check = style->subElementRect(QStyle::SE_ItemViewItemCheckIndicator, &opt, widget);
    // Фон во всю строку, затем ячейка без флажка правее места флажка и кружок на его месте.
    style->drawPrimitive(QStyle::PE_PanelItemViewItem, &opt, painter, widget);
    QStyleOptionViewItem rest = opt;
    rest.features &= ~QStyleOptionViewItem::HasCheckIndicator;
    rest.rect.setLeft(check.right() + 1);
    style->drawControl(QStyle::CE_ItemViewItem, &rest, painter, widget);
    QStyleOptionButton radio;
    radio.rect = check;
    radio.palette = opt.palette;
    radio.state = (opt.state & QStyle::State_Enabled) | (opt.checkState == Qt::Checked ? QStyle::State_On : QStyle::State_Off);
    if (opt.state & QStyle::State_MouseOver)
        radio.state |= QStyle::State_MouseOver;
    style->drawPrimitive(QStyle::PE_IndicatorRadioButton, &radio, painter, widget);
}

} // namespace dno
