#include "ui/common/combodelegate.h"

#include <QAbstractItemView>
#include <QApplication>
#include <QComboBox>
#include <QPainter>
#include <QStyle>
#include <QStandardItemModel>
#include <QStyleOptionComboBox>
#include <QTimer>

#include <algorithm>

namespace dno {

ComboBoxDelegate::ComboBoxDelegate(int valueRole, Provider provider, QObject *parent)
    : QStyledItemDelegate(parent), m_role(valueRole), m_provider(std::move(provider))
{
}

bool ComboBoxDelegate::hasChoice(const QModelIndex &index) const
{
    if (!index.isValid())
        return false;
    return m_filter ? m_filter(index) : bool(index.flags() & Qt::ItemIsEditable);
}

void ComboBoxDelegate::openOnClick(QAbstractItemView *view, std::function<bool()> allowed)
{
    connect(view, &QAbstractItemView::clicked, this, [this, view, allowed](const QModelIndex &index) {
        if (view->itemDelegateForIndex(index) != this || !hasChoice(index) || (allowed && !allowed()))
            return;
        view->setCurrentIndex(index);
        view->edit(index);
    });
}

QWidget *ComboBoxDelegate::createEditor(QWidget *parent, const QStyleOptionViewItem &, const QModelIndex &index) const
{
    if (!hasChoice(index))
        return nullptr;
    auto *combo = new QComboBox(parent);
    combo->setAutoFillBackground(true);
    if (!m_toolTip.isEmpty())
        combo->setToolTip(m_toolTip);
    for (const Choice &choice : m_provider(index)) {
        combo->addItem(choice.text, choice.value);
        const int row = combo->count() - 1;
        if (!choice.toolTip.isEmpty())
            combo->setItemData(row, choice.toolTip, Qt::ToolTipRole);
        if (!choice.enabled) {
            if (auto *model = qobject_cast<QStandardItemModel *>(combo->model())) {
                if (QStandardItem *item = model->item(row))
                    item->setEnabled(false);
            }
        }
    }
    // Выбор записывается сразу, без отдельного подтверждения.
    connect(combo, &QComboBox::activated, combo, [this, combo] {
        auto *self = const_cast<ComboBoxDelegate *>(this);
        emit self->commitData(combo);
        emit self->closeEditor(combo);
    });
    QTimer::singleShot(0, combo, [combo] { combo->showPopup(); });
    return combo;
}

void ComboBoxDelegate::setEditorData(QWidget *editor, const QModelIndex &index) const
{
    auto *combo = static_cast<QComboBox *>(editor);
    const QVariant value = index.data(m_role);
    int found = -1;
    for (int row = 0; row < combo->count() && found < 0; ++row) {
        const QVariant item = combo->itemData(row);
        if (item == value || (item.toString().isEmpty() && !value.isValid()))
            found = row;
    }
    combo->setCurrentIndex(std::max(0, found));
}

void ComboBoxDelegate::setModelData(QWidget *editor, QAbstractItemModel *model, const QModelIndex &index) const
{
    auto *combo = static_cast<QComboBox *>(editor);
    model->setData(index, combo->currentData(), m_role);
    if (m_writesText)
        model->setData(index, combo->currentText(), Qt::EditRole);
    if (m_committed)
        m_committed(index);
}

void ComboBoxDelegate::updateEditorGeometry(QWidget *editor, const QStyleOptionViewItem &option, const QModelIndex &) const
{
    editor->setGeometry(option.rect);
}

void ComboBoxDelegate::paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const
{
    if (!hasChoice(index)) {
        QStyledItemDelegate::paint(painter, option, index);
        return;
    }
    // Фон строки (выделение) - как у остальных ячеек, поле со списком поверх во всю ячейку.
    QStyleOptionViewItem background = option;
    initStyleOption(&background, index);
    const QString text = background.text;
    background.text.clear();
    QStyle *style = option.widget ? option.widget->style() : QApplication::style();
    style->drawControl(QStyle::CE_ItemViewItem, &background, painter, option.widget);
    QStyleOptionComboBox combo;
    combo.initFrom(option.widget);
    combo.rect = option.rect;
    combo.state = (option.state & QStyle::State_Enabled) | QStyle::State_Enabled;
    if (option.state & QStyle::State_MouseOver)
        combo.state |= QStyle::State_MouseOver;
    combo.frame = true;
    const QRect label = style->subControlRect(QStyle::CC_ComboBox, &combo, QStyle::SC_ComboBoxEditField, option.widget);
    combo.currentText = combo.fontMetrics.elidedText(text, Qt::ElideRight, std::max(0, label.width()));
    combo.currentIcon = background.icon;
    combo.iconSize = background.decorationSize;
    const QVariant foreground = index.data(Qt::ForegroundRole);
    if (foreground.canConvert<QColor>())
        combo.palette.setColor(QPalette::ButtonText, foreground.value<QColor>());
    style->drawComplexControl(QStyle::CC_ComboBox, &combo, painter, option.widget);
    style->drawControl(QStyle::CE_ComboBoxLabel, &combo, painter, option.widget);
}

} // namespace dno
