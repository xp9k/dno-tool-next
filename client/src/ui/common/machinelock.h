#pragma once

#include <QAbstractButton>
#include <QAbstractItemView>
#include <QAbstractSpinBox>
#include <QComboBox>
#include <QLineEdit>
#include <QList>
#include <QPlainTextEdit>
#include <QSlider>
#include <QTextEdit>
#include <QWidget>

namespace dno {

// Окно параметров машины у пользователя службы без прав администратора: поля и кнопки только для
// просмотра (запись ядро отклонило бы кодом 403). keep - элементы, которые остаются рабочими (закрыть).
inline void lockForViewing(QWidget *window, const QList<QWidget *> &keep = {})
{
    if (!window)
        return;
    const QList<QWidget *> children = window->findChildren<QWidget *>();
    for (QWidget *widget : children) {
        if (keep.contains(widget))
            continue;
        if (auto *edit = qobject_cast<QLineEdit *>(widget))
            edit->setReadOnly(true);
        else if (auto *text = qobject_cast<QPlainTextEdit *>(widget))
            text->setReadOnly(true);
        else if (auto *rich = qobject_cast<QTextEdit *>(widget))
            rich->setReadOnly(true);
        else if (auto *view = qobject_cast<QAbstractItemView *>(widget))
            view->setEditTriggers(QAbstractItemView::NoEditTriggers);
        else if (qobject_cast<QAbstractButton *>(widget) || qobject_cast<QAbstractSpinBox *>(widget)
                 || qobject_cast<QComboBox *>(widget) || qobject_cast<QSlider *>(widget))
            widget->setEnabled(false);
    }
}

} // namespace dno
