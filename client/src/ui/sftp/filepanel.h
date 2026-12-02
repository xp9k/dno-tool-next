#pragma once

// Панель файлового командера «Обмен файлами»: тулбар, адресная строка с крошками,
// дерево с перетаскиванием, сортировка с «..» и папками впереди. Листинг и операции
// выполняет ядро; локальная панель - каталоги этой машины, удалённая - хоста по SFTP.

#include "ui/main/toolbars.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QPointer>
#include <QSortFilterProxyModel>
#include <QStandardItem>
#include <QStringList>
#include <QTreeView>
#include <QWidget>

class QComboBox;
class QHBoxLayout;
class QLineEdit;
class QPushButton;
class QScrollArea;
class QStandardItemModel;

namespace dno {

class SftpDialog;

// Роли элемента имени: «..», каталог, нет атрибутов, размер, права, время изменения.
enum FileItemRole {
    ParentDirRole = Qt::UserRole + 1,
    IsDirRole = Qt::UserRole + 2,
    AttrsMissingRole = Qt::UserRole + 3,
    FileSizeRole = Qt::UserRole + 4,
    FileModeRole = Qt::UserRole + 5,
    FileMtimeRole = Qt::UserRole + 6,
};

// Размер для колонки «Размер»: «512 Б», «1.5 КБ», «2 МБ».
QString formatFileSize(qint64 size);
// Права для колонки «Права»: последние три символа восьмеричной записи.
QString permissionsText(qint64 mode);
// Время изменения: «ГГГГ-ММ-ДД чч:мм:сс» (местное время), пусто без времени.
QString modifiedText(double mtime);
// Представление строки, как repr() Python (для текстов ошибок имени).
QString pythonRepr(const QString &text);

// Проверка одного имени: пустая строка - имя допустимо, иначе текст ошибки.
QString validateFileName(const QString &name, bool local);
// Путь потомка: удалённый - через «/», локальный - разделителем системы.
QString remoteChildPath(const QString &directory, const QString &name);
QString localChildPath(const QString &directory, const QString &name);
// Домашний каталог для локальной панели: USERPROFILE (HOME в Linux), как os.path.expanduser.
QString localHomePath();
// Нормализация удалённого пути (posixpath.normpath) и его родитель (PurePosixPath.parent).
QString posixNormPath(const QString &path);
QString posixParent(const QString &path);

// Стек просмотренных путей: назад и вперёд, как в браузере.
class NavigationHistory
{
public:
    explicit NavigationHistory(const QString &initial = QString());
    void navigate(const QString &path);
    QString back();
    QString forward();
    bool canBack() const { return m_index > 0; }
    bool canForward() const { return m_index >= 0 && m_index < int(m_items.size()) - 1; }
    QString current() const;
    QString item(int offset) const;

private:
    QStringList m_items;
    int m_index = -1;
};

// Сортировка: «..» всегда первым (с учётом порядка), папки перед файлами, размер - числом.
class NameSortProxyModel : public QSortFilterProxyModel
{
    Q_OBJECT

public:
    using QSortFilterProxyModel::QSortFilterProxyModel;
    void sort(int column, Qt::SortOrder order = Qt::AscendingOrder) override;

protected:
    bool lessThan(const QModelIndex &left, const QModelIndex &right) const override;

private:
    Qt::SortOrder m_order = Qt::AscendingOrder;
};

// Адресная строка: кнопки сегментов пути, режим ручного ввода (Ctrl+L, Enter, Esc).
class BreadcrumbBar : public QWidget
{
    Q_OBJECT

public:
    explicit BreadcrumbBar(bool remote, QWidget *parent = nullptr);
    void setPath(const QString &path);
    QString path() const { return m_path; }
    void enterEdit();
    void exitEdit();
    bool editing() const;
    QStringList crumbLabels() const;
    QLineEdit *lineEdit() const { return m_edit; }

signals:
    void pathRequested(const QString &path);

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;
    void focusOutEvent(QFocusEvent *event) override;

private:
    QStringList parts(const QString &path) const;
    QString joinParts(const QStringList &parts, int upto) const;
    void rebuild();
    QPushButton *makeCrumb(const QString &label, const QString &target);

    bool m_remote;
    QString m_path;
    QHBoxLayout *m_crumbLayout;
    QWidget *m_crumbWidget;
    QScrollArea *m_scroll;
    QLineEdit *m_edit;
    QPushButton *m_editButton;
};

class FilePanel;

// Дерево панели: перетаскивание между панелями, внутри панели и из проводника.
class FileTreeView : public QTreeView
{
    Q_OBJECT

public:
    static constexpr const char *MimeType = "application/x-dno-tool-sftp-items";

    FileTreeView(bool remote, FilePanel *panel);

signals:
    void externalDrop(const QStringList &paths, const QString &targetPath);
    void internalDrop(bool sourceRemote, const QString &payload, const QString &targetPath);

protected:
    void startDrag(Qt::DropActions supportedActions) override;
    void dragEnterEvent(QDragEnterEvent *event) override;
    void dragMoveEvent(QDragMoveEvent *event) override;
    void dropEvent(QDropEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;

private:
    QString dropTargetPath(const QPoint &pos) const;

    bool m_remote;
    FilePanel *m_panel;
};

// Тулбар панели: тот же вид, что у тулбаров главного окна.
class FilePanelToolbar : public BaseToolbar
{
    Q_OBJECT

public:
    using BaseToolbar::BaseToolbar;
    using BaseToolbar::addIconAction;
};

class FilePanel : public QWidget
{
    Q_OBJECT

public:
    FilePanel(bool remote, SftpDialog *dialog, QWidget *parent = nullptr);

    bool isRemote() const { return m_remote; }
    QString currentPath() const { return m_currentPath; }
    void setCurrentPathText(const QString &path);
    FilePanelToolbar *toolbar() const { return m_toolbar; }
    BreadcrumbBar *breadcrumb() const { return m_breadcrumb; }
    FileTreeView *view() const { return m_view; }
    QStandardItemModel *model() const { return m_model; }
    QComboBox *driveCombo() const { return m_driveCombo; }
    const NavigationHistory &history() const { return m_history; }
    QList<QAction *> toolbarActions() const { return m_toolbarActions; }
    // Идентификатор окна для перетаскивания: перенос между разными окнами запрещён.
    QString dragSessionId() const;

    void setInitialPath(const QString &path);
    void navigate(const QString &path);
    void goUp();
    void goBack();
    void goForward();
    void goHome();
    void refresh();
    void cancelListing();

    QList<QStandardItem *> selectedItems() const;
    // Путь объекта текущего каталога (с проверкой имени); ошибка - пустая строка и текст.
    QString joinPath(const QString &name, QString *error = nullptr) const;
    QString joinPathForTarget(const QString &target, const QString &name, QString *error = nullptr) const;

    void createFolder();
    void createFile();
    void deleteSelected();
    void renameSelected();
    void copyPath();
    void transferToOther();
    void archiveSelected();
    void extractSelected();
    void onDoubleClicked(const QModelIndex &index);
    // Двойной щелчок мышью: Qt следом за doubleClicked сам посылает activated для той же строки.
    void onMouseDoubleClicked(const QModelIndex &index);
    // Enter и активация одним щелчком (если стиль так настроен).
    void onItemActivated(const QModelIndex &index);
    // Меню панели в точке окна дерева (для тестов - без показа).
    QMenu *buildContextMenu();
    // Применить листинг каталога, полученный от ядра.
    void applyListing(const QString &path, const QJsonArray &entries, const QString &mode);

signals:
    void activated();
    void pathChanged(const QString &path);
    void selectionChanged(int count, qint64 bytes);

private:
    void buildToolbar();
    void setupHeader();
    void populateDrives();
    void onDriveChanged(int index);
    void requestListing(const QString &path, const QString &mode);
    void renderBatch();
    void appendEntry(QStandardItemModel *model, const QJsonObject &entry);
    void finishRender();
    void onSelectionChanged();
    void onContextMenu(const QPoint &pos);
    void onExternalDrop(const QStringList &paths, const QString &target);
    void onInternalDrop(bool sourceRemote, const QString &payload, const QString &target);
    void moveItems(const QJsonArray &items, const QString &target);
    void importLocal(const QStringList &paths, const QString &target);
    void createObject(const QString &operation, const QString &title, const QString &prompt);
    QStandardItemModel *newModel();

    bool m_remote;
    SftpDialog *m_dialog;
    QString m_currentPath;
    NavigationHistory m_history;
    FilePanelToolbar *m_toolbar = nullptr;
    QList<QAction *> m_toolbarActions;
    QComboBox *m_driveCombo = nullptr;
    BreadcrumbBar *m_breadcrumb = nullptr;
    QStandardItemModel *m_model = nullptr;
    NameSortProxyModel *m_proxy = nullptr;
    FileTreeView *m_view = nullptr;
    int m_generation = 0;
    // Строка уже обработана двойным щелчком: следующий за ним activated игнорируется.
    bool m_swallowActivated = false;
    // Порционное заполнение новой модели: 128 строк за такт, затем замена.
    QPointer<QStandardItemModel> m_renderModel;
    QJsonArray m_renderEntries;
    int m_renderIndex = 0;
    QString m_renderPath;
    QString m_renderMode;
    int m_renderGeneration = 0;
};

} // namespace dno
