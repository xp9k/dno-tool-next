#pragma once

#include <QStyledItemDelegate>

namespace dno {

// Флажок по центру ячейки таблицы; щелчок в любом месте ячейки или пробел переключает его.
// Для столбцов, где в ячейке только флажок (Qt::ItemIsUserCheckable без текста).
class CenteredCheckDelegate : public QStyledItemDelegate
{
public:
    using QStyledItemDelegate::QStyledItemDelegate;

    void paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const override;
    bool editorEvent(QEvent *event, QAbstractItemModel *model, const QStyleOptionViewItem &option,
                     const QModelIndex &index) override;
};

} // namespace dno
