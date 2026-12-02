#include "ui/common/checkablecombo.h"

#include <QEvent>
#include <QLineEdit>
#include <QListView>
#include <QMouseEvent>
#include <QStandardItemModel>
#include <QStyledItemDelegate>

namespace dno {

CheckableComboBox::CheckableComboBox(QWidget *parent) : QComboBox(parent)
{
    setView(new QListView(this));
    view()->viewport()->installEventFilter(this);
    setItemDelegate(new QStyledItemDelegate(this));
    // Редактируемое поле только для показа текста отметок.
    setEditable(true);
    lineEdit()->setReadOnly(true);
    lineEdit()->setAlignment(Qt::AlignLeft);
    connect(model(), &QAbstractItemModel::dataChanged, this, &CheckableComboBox::updateDisplayText);
    updateDisplayText();
}

QStandardItemModel *CheckableComboBox::standardModel() const
{
    return qobject_cast<QStandardItemModel *>(model());
}

void CheckableComboBox::toggle(const QModelIndex &index)
{
    QStandardItem *item = standardModel()->itemFromIndex(index);
    if (!item || !item->isEnabled())
        return;
    const bool checked = item->checkState() != Qt::Checked;
    item->setCheckState(checked ? Qt::Checked : Qt::Unchecked);
    emit itemCheckStateChanged(item->text(), checked);
}

bool CheckableComboBox::eventFilter(QObject *watched, QEvent *event)
{
    // Вся строка переключается одинаково, щелчок не закрывает список.
    if (watched == view()->viewport() &&
        (event->type() == QEvent::MouseButtonPress || event->type() == QEvent::MouseButtonRelease)) {
        auto *mouse = static_cast<QMouseEvent *>(event);
        if (mouse->button() == Qt::LeftButton) {
            const QModelIndex index = view()->indexAt(mouse->position().toPoint());
            if (index.isValid()) {
                if (event->type() == QEvent::MouseButtonPress) {
                    view()->setCurrentIndex(index);
                    toggle(index);
                }
                return true;
            }
        }
    }
    return QComboBox::eventFilter(watched, event);
}

void CheckableComboBox::updateDisplayText()
{
    const QStringList checked = checkedItems();
    const QString text = checked.isEmpty() ? QStringLiteral("Выберите элементы") : checked.join(QStringLiteral(", "));
    lineEdit()->setText(text);
    setToolTip(text);
}

void CheckableComboBox::hidePopup()
{
    QComboBox::hidePopup();
    updateDisplayText();
}

void CheckableComboBox::addCheckableItem(const QString &text, bool checked)
{
    addItem(text);
    QStandardItem *item = standardModel()->item(count() - 1);
    item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
    item->setCheckState(checked ? Qt::Checked : Qt::Unchecked);
    updateDisplayText();
}

QStringList CheckableComboBox::checkedItems() const
{
    QStringList out;
    for (int i = 0; i < count(); ++i)
        if (standardModel()->item(i)->checkState() == Qt::Checked)
            out.append(itemText(i));
    return out;
}

QStringList CheckableComboBox::allItems() const
{
    QStringList out;
    for (int i = 0; i < count(); ++i)
        out.append(itemText(i));
    return out;
}

bool CheckableComboBox::setItemChecked(const QString &text, bool checked)
{
    const int index = findText(text);
    if (index < 0)
        return false;
    standardModel()->item(index)->setCheckState(checked ? Qt::Checked : Qt::Unchecked);
    updateDisplayText();
    emit itemCheckStateChanged(itemText(index), checked);
    return true;
}

void CheckableComboBox::setCheckedItems(const QStringList &texts)
{
    {
        const QSignalBlocker blocker(model());
        for (int i = 0; i < count(); ++i)
            standardModel()->item(i)->setCheckState(texts.contains(itemText(i)) ? Qt::Checked : Qt::Unchecked);
    }
    updateDisplayText();
}

void CheckableComboBox::clearAll()
{
    clear();
    updateDisplayText();
}

} // namespace dno
