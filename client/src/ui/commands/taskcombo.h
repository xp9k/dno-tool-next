#pragma once

#include <QComboBox>
#include <QIcon>
#include <QJsonArray>
#include <QJsonObject>
#include <QLineEdit>
#include <QPointer>
#include "ui/common/filterproxy.h"
#include <QSortFilterProxyModel>
#include <QStandardItemModel>
#include <QTreeView>

#include <optional>

class QLabel;

namespace dno {

// Роль с полным объектом задачи.
inline constexpr int TaskDataRole = Qt::UserRole + 1;

// Строка комбобокса: путь задачи сегментами с иконками через « → »; при нехватке
// места обрезается начало пути.
class TaskPathLineEdit : public QLineEdit
{
    Q_OBJECT

public:
    struct Segment {
        QIcon icon;
        QString text;
    };

    explicit TaskPathLineEdit(QWidget *parent = nullptr);
    void setPathSegments(const QList<Segment> &segments);
    void clearSegments();
    QList<Segment> segments() const { return m_segments; }

protected:
    void paintEvent(QPaintEvent *event) override;

private:
    QRect contentRect() const;

    QList<Segment> m_segments;
};

class TaskComboBox;

// Дерево в выпадающем списке: щелчок по задаче выбирает её и закрывает список.
class TaskTreeView : public QTreeView
{
    Q_OBJECT

public:
    explicit TaskTreeView(TaskComboBox *combo);

protected:
    void mousePressEvent(QMouseEvent *event) override;

private:
    TaskComboBox *m_combo;
};

// Дерево категорий и задач commands.json.
class TaskTreeModel : public QStandardItemModel
{
    Q_OBJECT

public:
    explicit TaskTreeModel(QObject *parent = nullptr);
    void loadData(const QJsonArray &data);
    void refreshIcons();
    QModelIndex findFirstTask(const QModelIndex &parent = {}) const;
    QModelIndex findTaskByIid(const QString &iid, const QModelIndex &parent = {}) const;

private:
    void populate(QStandardItem *parent, const QJsonArray &data);
};

// Фильтр: запрос без учёта регистра в имени задачи или в полном пути.
class TaskFilterProxyModel : public FilterProxyModel
{
    Q_OBJECT

public:
    explicit TaskFilterProxyModel(QObject *parent = nullptr);
    void setQuery(const QString &text);
    QString query() const { return m_query; }

protected:
    bool filterAcceptsRow(int sourceRow, const QModelIndex &sourceParent) const override;

private:
    QString m_query;
};

// Выбор задачи: дерево категорий в выпадающем списке с поиском.
class TaskComboBox : public QComboBox
{
    Q_OBJECT

public:
    explicit TaskComboBox(QWidget *parent = nullptr);

    void loadTasks(const QJsonArray &data);
    void expandAllItems(const QModelIndex &index = {});
    void selectFirstTask();
    std::optional<QJsonObject> selectedTask() const { return m_selected; }
    QString selectedTaskIid() const;
    void refreshIcons();
    void setFilterText(const QString &text);
    QString filterText() const;
    void clearFilter();
    TaskTreeModel *taskModel() const { return m_model; }
    TaskTreeView *treeView() const { return m_tree; }
    TaskPathLineEdit *pathEdit() const { return m_pathEdit; }
    QLineEdit *filterEdit() const { return m_filterEdit; }

    void showPopup() override;
    void hidePopup() override;
    // Выбор задачи по индексу дерева (прокси).
    void selectTaskAt(const QModelIndex &proxyIndex);

signals:
    // Пустой объект - выбора нет.
    void taskSelected(const QJsonObject &task);

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    void onFilterTextChanged(const QString &text);
    void applyFilterVisibility();
    void updateEmptyState();
    void ensureFilterWidgets();
    // Открытый список выше стандартного в PopupHeightFactor раз (в пределах экрана).
    void enlargePopup();
    QModelIndex firstTaskProxy(const QModelIndex &parent = {}) const;
    void selectFirstVisible();
    QList<TaskPathLineEdit::Segment> pathSegments(QModelIndex sourceIndex) const;

    TaskTreeModel *m_model;
    TaskFilterProxyModel *m_filter;
    TaskTreeView *m_tree;
    TaskPathLineEdit *m_pathEdit;
    std::optional<QJsonObject> m_selected;
    bool m_sizedWithTasks = false;
    QPointer<QLineEdit> m_filterEdit;
    QPointer<QLabel> m_filterEmpty;
};

} // namespace dno
