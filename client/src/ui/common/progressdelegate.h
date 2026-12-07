#pragma once

// Полоса хода в ячейке таблицы или дерева: значение - QPoint(занято, всего) в роли role,
// поверх полосы - текст ячейки. Без значения ячейка рисуется обычным образом. Полоса - во всю
// ячейку, padding - поля вокруг неё.

#include <QMargins>
#include <QStyledItemDelegate>

#include <memory>

class QProgressBar;

namespace dno {

class ProgressDelegate : public QStyledItemDelegate
{
public:
    explicit ProgressDelegate(int role, QObject *parent = nullptr, const QMargins &padding = {})
        : QStyledItemDelegate(parent), m_role(role), m_padding(padding)
    {
    }
    ~ProgressDelegate() override;

    void paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const override;

protected:
    int role() const { return m_role; }
    QMargins padding() const { return m_padding; }

private:
    int m_role;
    QMargins m_padding;
    // Скрытая полоса: стиль (и правила темы для QProgressBar) рисует полосу ячейки как её.
    mutable std::unique_ptr<QProgressBar> m_bar;
};

} // namespace dno
