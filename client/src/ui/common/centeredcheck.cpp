#include "ui/common/centeredcheck.h"

#include <QAbstractItemModel>
#include <QApplication>
#include <QEvent>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QStyle>
#include <QStyleOptionButton>

namespace dno {

namespace {

bool isChecked(const QModelIndex &index)
{
    return index.data(Qt::CheckStateRole).toInt() == Qt::Checked;
}

QRect indicatorRect(QStyle *style, const QStyleOptionViewItem &option, const QWidget *widget)
{
    QStyleOptionButton button;
    const QSize size = style->subElementRect(QStyle::SE_CheckBoxIndicator, &button, widget).size();
    QRect rect(QPoint(0, 0), size);
    rect.moveCenter(option.rect.center());
    return rect;
}

} // namespace

void CenteredCheckDelegate::paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const
{
    QStyleOptionViewItem opt(option);
    initStyleOption(&opt, index);
    const QWidget *widget = opt.widget;
    QStyle *style = widget ? widget->style() : QApplication::style();
    // Фон и выделение - без своего флажка и текста.
    opt.features &= ~QStyleOptionViewItem::HasCheckIndicator;
    opt.text.clear();
    style->drawControl(QStyle::CE_ItemViewItem, &opt, painter, widget);
    if (!(index.flags() & Qt::ItemIsUserCheckable) && !index.data(Qt::CheckStateRole).isValid())
        return;
    QStyleOptionButton check;
    check.rect = indicatorRect(style, option, widget);
    check.state = (index.flags() & Qt::ItemIsEnabled ? QStyle::State_Enabled : QStyle::State_None)
                  | (isChecked(index) ? QStyle::State_On : QStyle::State_Off);
    style->drawPrimitive(QStyle::PE_IndicatorCheckBox, &check, painter, widget);
}

bool CenteredCheckDelegate::editorEvent(QEvent *event, QAbstractItemModel *model, const QStyleOptionViewItem &option,
                                        const QModelIndex &index)
{
    if (!(index.flags() & Qt::ItemIsUserCheckable) || !(index.flags() & Qt::ItemIsEnabled))
        return false;
    const QEvent::Type kind = event->type();
    if (kind == QEvent::MouseButtonDblClick)
        return true;
    bool toggle = false;
    if (kind == QEvent::MouseButtonRelease) {
        auto *mouse = static_cast<QMouseEvent *>(event);
        toggle = mouse->button() == Qt::LeftButton && option.rect.contains(mouse->position().toPoint());
    } else if (kind == QEvent::KeyPress) {
        const int key = static_cast<QKeyEvent *>(event)->key();
        toggle = key == Qt::Key_Space || key == Qt::Key_Select;
    }
    if (!toggle)
        return kind == QEvent::MouseButtonPress;
    model->setData(index, isChecked(index) ? Qt::Unchecked : Qt::Checked, Qt::CheckStateRole);
    return true;
}

} // namespace dno
