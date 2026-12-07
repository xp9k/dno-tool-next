#pragma once

// Ячейка таблицы или дерева с выбором из списка. Редактируемая ячейка нарисована полем со
// списком и сама, без правки, показывает, что её можно выбрать; openOnClick открывает список
// одним щелчком, выбор сразу записывается в модель (значение - в роль valueRole, подпись при
// setWritesText - в Qt::EditRole). Размер строки не меняется: поле рисуется во всю ячейку.

#include <QStyledItemDelegate>

#include <functional>

class QAbstractItemView;
class QComboBox;

namespace dno {

class ComboBoxDelegate : public QStyledItemDelegate
{
public:
    struct Choice {
        QVariant value;
        QString text;
        // Недоступный пункт виден серым, подсказка - почему.
        bool enabled = true;
        QString toolTip;
    };
    using Provider = std::function<QList<Choice>(const QModelIndex &)>;

    ComboBoxDelegate(int valueRole, Provider provider, QObject *parent = nullptr);

    // Подпись выбора пишется в Qt::EditRole (иначе текст ячейки задаёт сама модель).
    void setWritesText(bool on) { m_writesText = on; }
    void setEditorToolTip(const QString &text) { m_toolTip = text; }
    // Ячейки с выбором; по умолчанию - с флагом редактирования.
    void setCellFilter(std::function<bool(const QModelIndex &)> filter) { m_filter = std::move(filter); }
    // Вызывается после записи выбора в модель.
    void setCommitted(std::function<void(const QModelIndex &)> committed) { m_committed = std::move(committed); }
    // Один щелчок по ячейке с этим делегатом открывает список (allowed - когда можно).
    void openOnClick(QAbstractItemView *view, std::function<bool()> allowed = {});

    bool hasChoice(const QModelIndex &index) const;

    QWidget *createEditor(QWidget *parent, const QStyleOptionViewItem &option, const QModelIndex &index) const override;
    void setEditorData(QWidget *editor, const QModelIndex &index) const override;
    void setModelData(QWidget *editor, QAbstractItemModel *model, const QModelIndex &index) const override;
    void updateEditorGeometry(QWidget *editor, const QStyleOptionViewItem &option, const QModelIndex &index) const override;
    void paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const override;

private:
    int m_role;
    Provider m_provider;
    bool m_writesText = false;
    QString m_toolTip;
    std::function<bool(const QModelIndex &)> m_filter;
    std::function<void(const QModelIndex &)> m_committed;
};

} // namespace dno
