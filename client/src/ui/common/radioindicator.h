#pragma once

// Отметка строки радиокнопкой: элемент с флажком рисуется кружком выбора (один из многих).
// Остальное (фон, значок, текст) - как у обычной ячейки; щелчок обрабатывает базовый делегат.

#include <QStyledItemDelegate>

namespace dno {

class RadioCheckDelegate : public QStyledItemDelegate
{
public:
    using QStyledItemDelegate::QStyledItemDelegate;

    void paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const override;
};

} // namespace dno
