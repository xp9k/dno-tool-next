#pragma once

#include <QComboBox>
#include <QStringList>

class QStandardItemModel;

namespace dno {

// Выпадающий список с галочками: щелчок по строке переключает отметку, список не
// закрывается; в поле - отмеченные элементы через запятую.
class CheckableComboBox : public QComboBox
{
    Q_OBJECT

public:
    explicit CheckableComboBox(QWidget *parent = nullptr);

    void addCheckableItem(const QString &text, bool checked = false);
    QStringList checkedItems() const;
    QStringList allItems() const;
    // Отметить или снять элемент по тексту; сигнал отправляется, как при щелчке.
    bool setItemChecked(const QString &text, bool checked);
    // Отметить только перечисленные, остальные снять (без сигналов).
    void setCheckedItems(const QStringList &texts);
    void clearAll();
    void hidePopup() override;

signals:
    void itemCheckStateChanged(const QString &text, bool checked);

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    QStandardItemModel *standardModel() const;
    void toggle(const QModelIndex &index);
    void updateDisplayText();
};

} // namespace dno
