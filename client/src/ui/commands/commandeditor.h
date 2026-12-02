#pragma once

#include <QDialog>
#include <QJsonArray>
#include <QJsonObject>
#include <QStandardItemModel>
#include <QStyledItemDelegate>
#include <QTreeView>

#include <functional>
#include <optional>
#include <set>
#include <vector>

class QCheckBox;
class QGroupBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QSpinBox;
class QSplitter;
class QTableWidget;
class QToolButton;

namespace dno {

class CoreConnection;

// Перенос старого флага задачи desktop_session в её SSH-шаги.
QJsonObject moveDesktopSessionToSteps(QJsonObject task);

// Дерево категорий и задач редактора.
class TaskEditModel : public QStandardItemModel
{
    Q_OBJECT

public:
    static constexpr int DataRole = Qt::UserRole + 1;

    explicit TaskEditModel(int defaultTimeout, QObject *parent = nullptr);

    QJsonObject defaultTask() const;
    void loadData(const QJsonArray &data);
    std::optional<QJsonObject> taskData(const QModelIndex &index) const;
    bool isCategory(const QModelIndex &index) const;
    bool addItem(const QModelIndex &parent, QJsonObject data, bool isCategory);
    bool removeItem(const QModelIndex &index);
    bool updateItem(const QModelIndex &index, QJsonObject data);
    QJsonArray dataStructure(const QModelIndex &parent = {}) const;
    void refreshIcons();

    bool dropMimeData(const QMimeData *data, Qt::DropAction action, int row, int column,
                      const QModelIndex &parent) override;

signals:
    void structureChanged();

private:
    void populate(QStandardItem *parent, const QJsonArray &data);

    int m_defaultTimeout;
};

// Дерево редактора: бросить можно только в категорию или в корень; щелчок по пустому
// месту снимает выделение.
class EditorTreeView : public QTreeView
{
    Q_OBJECT

public:
    explicit EditorTreeView(QWidget *parent = nullptr);

signals:
    void dataChangedByDrop();

protected:
    void dropEvent(QDropEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
};

// Значок типа шага по центру ячейки.
class CommandTypeDelegate : public QStyledItemDelegate
{
    Q_OBJECT

public:
    static constexpr int IconSize = 24;
    using QStyledItemDelegate::QStyledItemDelegate;
    QSize sizeHint(const QStyleOptionViewItem &option, const QModelIndex &index) const override;
    void paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const override;
    static QIcon displayIcon(const QIcon &icon, const QStyleOptionViewItem &option, const QSize &size);
};

// Значки включённых режимов SSH-шага.
class CommandModesDelegate : public CommandTypeDelegate
{
    Q_OBJECT

public:
    static constexpr int Gap = 6;
    using CommandTypeDelegate::CommandTypeDelegate;
    QSize sizeHint(const QStyleOptionViewItem &option, const QModelIndex &index) const override;
    void paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const override;
    bool helpEvent(QHelpEvent *event, QAbstractItemView *view, const QStyleOptionViewItem &option,
                   const QModelIndex &index) override;

    struct Mode {
        const char *flag;
        const char *icon;
        const char *label;
    };
    static const std::vector<Mode> &modes();

private:
    static QRect iconRect(const QRect &cell, int position, int count);
};

// Первые три строки шага с подсветкой Bash.
class CommandPreviewDelegate : public QStyledItemDelegate
{
    Q_OBJECT

public:
    static constexpr int MaxLines = 3;
    using QStyledItemDelegate::QStyledItemDelegate;
    QSize sizeHint(const QStyleOptionViewItem &option, const QModelIndex &index) const override;
    void paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const override;
};

// Редактор задач. Задачи сохраняются в
// ядро (PUT /commands): «Применить», «Ok» и вопрос при закрытии.
class CommandEditorDialog : public QDialog
{
    Q_OBJECT

public:
    CommandEditorDialog(CoreConnection *connection, const QJsonArray &tasks, int defaultTimeout, bool expand,
                        QWidget *parent = nullptr);

    TaskEditModel *model() const { return m_model; }
    EditorTreeView *treeView() const { return m_tree; }
    QLineEdit *nameEdit() const { return m_nameEdit; }
    QLineEdit *descriptionEdit() const { return m_descEdit; }
    QSpinBox *timeoutSpin() const { return m_timeout; }
    QCheckBox *sessionCheck() const { return m_session; }
    QLabel *paramsLabel() const { return m_paramsLabel; }
    QTableWidget *commandsTable() const { return m_commands; }
    QLineEdit *filterEdit() const { return m_filter; }
    QToolButton *deleteItemButton() const { return m_deleteItem; }
    QPushButton *applyButton() const { return m_applyButton; }
    QPushButton *ansibleButton() const { return m_ansibleButton; }
    bool isModified() const { return m_modified; }
    QJsonArray data() const { return m_model->dataStructure(); }

    // Для тестов: добавить без окон ввода.
    void addCategoryNamed(const QString &name, const QModelIndex &parent);
    void addCommandNamed(const QString &name, const QModelIndex &parent);
    void appendStep(const QJsonObject &step);
    void sortTree(std::optional<QModelIndex> target = std::nullopt);
    // Сохранение; колбэк получает итог (асинхронно).
    void applyChanges(std::function<void(bool)> done = {});

    void reject() override;

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    void populateCommandsTable(const QJsonArray &commands);
    void onSelectionChanged(const QModelIndex &current, const QModelIndex &previous);
    void loadEditor(const QModelIndex &current);
    void commitField(const QString &key, const QJsonValue &value);
    void restoreEmptyName();
    QModelIndex currentOrRootIndex() const;
    bool matchFilter(const QModelIndex &index) const;
    void applyTreeFilter();
    void showTreeContextMenu(const QPoint &pos);
    void updateDeleteButtonState(const QModelIndex &current);
    static QModelIndex resolveSortTarget(const QModelIndex &index);
    void sortGroupInPlace(const QModelIndex &parent);
    void sortTreeRecursive(const QModelIndex &parent);
    std::optional<QStringList> indexPathText(const QModelIndex &index) const;
    void restoreSelectionByPath(const std::optional<QStringList> &path);
    std::set<QStringList> collectExpandedPaths() const;
    void restoreExpandedPaths(const std::set<QStringList> &expanded);
    QModelIndex resolveAddParent(bool toRoot, std::optional<QModelIndex> parent) const;
    void addCategory(bool toRoot, std::optional<QModelIndex> parent = std::nullopt);
    void addCommand(bool toRoot, std::optional<QModelIndex> parent = std::nullopt);
    void selectLastChild(const QModelIndex &parent);
    void deleteItem();
    QStringList currentParams() const;
    void exportCommands();
    void importCommands();
    void importFromServer();
    void importAnsible();
    void importAnsibleInto(const QModelIndex &index, QJsonObject task, const QStringList &warnings);
    void showAnsibleSuccess(const QStringList &warnings, int added);
    void editParams();
    void addStepOfType(const QString &type);
    void editStep(int row);
    void deleteSelectedStep();
    void updateEditorFromSelection();
    void setModified();

    CoreConnection *m_connection;
    int m_defaultTimeout;
    bool m_expand;
    bool m_modified = false;
    bool m_loading = false;
    bool m_committing = false;
    bool m_downloading = false;
    TaskEditModel *m_model;
    EditorTreeView *m_tree;
    QToolButton *m_addFolder;
    QToolButton *m_addCommand;
    QToolButton *m_sort;
    QToolButton *m_deleteItem;
    QToolButton *m_expandAll;
    QToolButton *m_collapseAll;
    QToolButton *m_importServer;
    QLineEdit *m_filter;
    QGroupBox *m_editorFrame;
    QLineEdit *m_nameEdit;
    QLineEdit *m_descEdit;
    QSpinBox *m_timeout;
    QCheckBox *m_session;
    QLabel *m_paramsLabel;
    QPushButton *m_paramsButton;
    QTableWidget *m_commands;
    QPushButton *m_addSsh;
    QPushButton *m_addSftp;
    QPushButton *m_addLocal;
    QPushButton *m_removeStep;
    QPushButton *m_importButton;
    QPushButton *m_exportButton;
    QPushButton *m_ansibleButton;
    QSplitter *m_splitter;
    QPushButton *m_okButton;
    QPushButton *m_cancelButton;
    QPushButton *m_applyButton;
};

} // namespace dno
