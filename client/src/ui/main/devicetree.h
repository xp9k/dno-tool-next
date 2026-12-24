#pragma once

#include <QHash>
#include <QIcon>
#include <QJsonArray>
#include <QJsonObject>
#include <QPair>
#include <QSet>
#include <QStandardItemModel>
#include <QStringList>
#include <QTreeView>

#include <functional>

#include <optional>

namespace dno {

class CoreData;

// Хост, отмеченный в дереве, для списка устройств. У хоста удалённой ноды iid - составной
// «<iid хоста>@<iid ноды>», путь папок начинается с имени ноды.
struct CheckedHost {
    QString iid;
    QJsonObject host;
    QStringList folderPath;
};

// Секция удалённой ноды: дерево её хостов (формат hosts.json) и доступность.
struct NodeSection {
    QString iid;
    QString name;
    bool online = false;
    QJsonArray tree;
};

// Составной идентификатор хоста ноды и его разбор (protocol.hosts.node_host_ref).
QString nodeHostRef(const QString &nodeIid, const QString &hostIid);
// Нода хоста по составному идентификатору; пусто - локальный хост.
QString nodeOfRef(const QString &iid);

// Дерево устройств (одна колонка, заголовок скрыт).
//
// Изменения структуры (перетаскивание, папки, сортировка, удаление) делаются в модели и
// отправляются ядру целиком (`treeEdited` -> PUT /hosts/tree), ядро
// записывает его в hosts.json. Отметки хранятся только в окне.
class DeviceTreeView : public QTreeView
{
    Q_OBJECT

public:
    enum Role { KindRole = Qt::UserRole + 1, IidRole, HostJsonRole, CredentialRole, SudoRole, NodeRole, NodeNameRole };
    // Колонки режима мастера настройки.
    enum Column { NameColumn = 0, HostColumn, CredentialColumn, SudoColumn, MacColumn, ColumnCount };

    explicit DeviceTreeView(QWidget *parent = nullptr);

    // Режим шага мастера «Хосты»: колонки Имя/Адрес/Данные для входа/Sudo/MAC, без
    // отметок и статусов; адрес, учётные данные, sudo и MAC правятся в ячейках, новые
    // хосты сразу получают iid. Учётные данные берутся из data (черновик мастера).
    void setColumnsMode(CoreData *data);
    bool columnsMode() const { return m_columns; }
    // Только отметки: без перетаскивания, правки и контекстного меню (шаг мастера «Установка»).
    void setReadOnly(bool readOnly);
    bool isReadOnly() const { return m_readOnly; }
    // Один отмеченный хост (радиокнопки): папки без флажка, отметка хоста снимает прежнюю,
    // повторный щелчок отметку не снимает. Вызывать до loadSnapshot.
    void setSingleCheck(bool single);
    bool singleCheck() const { return m_single; }
    // Отмеченный хост режима одной отметки; пусто - не отмечен.
    QString singleCheckedIid() const;
    // Перечитать подписи колонки «Данные для входа» (учётные данные переименованы или удалены).
    void refreshCredentialLabels();
    QStandardItem *hostItem(const QString &iid) const;
    // Заменить данные хоста (окно хоста в мастере): имя, адрес и ячейки строки.
    void updateHost(const QString &iid, const QJsonObject &host);
    // Подпись учётных данных: «(наследовать)», имя или логин, «(учётные данные не найдены)».
    QString credentialLabel(const QString &iid) const;

    void loadSnapshot(const QJsonArray &tree);
    QJsonArray toApiTree() const;
    QList<CheckedHost> checkedHosts() const;
    // Снимок путей хостов «Папка → Хост».
    QHash<QString, QString> hostPaths() const;
    void setStatuses(const QHash<QString, bool> &statuses);
    void applyFilter(const QString &text);
    // Дополнительный отбор хостов для applyFilter (флажки окон): false - хост скрыт, папки без
    // видимых хостов тоже. Пусто - без отбора. После смены условий - applyFilter заново.
    using HostFilter = std::function<bool(const QString &iid, const QJsonObject &host)>;
    void setHostFilter(HostFilter filter) { m_hostFilter = std::move(filter); }
    QStringList expandedPaths() const;
    void setExpandedPaths(const QStringList &paths);
    QStandardItemModel *treeModel() const { return m_model; }

    // Действия тулбара и меню.
    void addFolderToCurrent();
    void sortCurrentGroup();
    // Перед переносом перетаскиванием: снимает выделение с потомков выделенных папок и со строк,
    // которые переносить нельзя (после сброса Qt удаляет все выделенные строки).
    void trimDragSelection();
    // Перенос перетаскиванием закончен: иконки, отметки папок, сохранение.
    void finishMove();
    void renameFolder(QStandardItem *item);
    void deleteSelected();
    void setAllChecked(bool checked);
    // Добавить хосты (формат hosts.json, без iid) в папку; ядро назначит iid при сохранении.
    void appendHosts(const QStringList &folderPath, const QList<QJsonObject> &hosts);
    // То же для элемента папки или корня; папка раскрывается и прокручивается в вид.
    void appendHostsTo(QStandardItem *target, const QList<QJsonObject> &hosts);
    // Папка импорта из сканера: выделенная папка, иначе корень (выделен хост - тоже корень).
    QStandardItem *importTargetFolder() const;
    struct HostEntry {
        QJsonObject host;
        QStringList folderPath;
    };
    QList<HostEntry> allHosts() const;
    // Импорт текста или .txt (перетаскивание): строки - хосты.
    int importText(QStandardItem *target, const QString &text);
    void setSshPort(int port) { m_sshPort = port; }
    // Есть хосты, которым ядро ещё не назначило iid (добавлены в окне, дерево не перечитано).
    bool hasHostsWithoutIid() const;
    void refreshIcons();
    // Свой значок хоста (окна со своими состояниями хостов): ключ для кэша и значок; пустой ключ -
    // обычный значок (default, online/offline). После смены состояний - updateHostIcons().
    using HostIconProvider = std::function<QPair<QString, QIcon>(const QString &iid, bool checked)>;
    void setHostIconProvider(HostIconProvider provider);
    void updateHostIcons();
    QStandardItem *targetGroupAt(const QPoint &pos) const;

    QStandardItem *folderByPath(const QStringList &path) const;
    QStringList pathOf(const QStandardItem *item) const;

    // Ноды первым уровнем (переключатель «Ноды»): локальные хосты - в секции «Эта машина»,
    // следом секции удалённых нод. Всё, что пишет hosts.json, работает от localRoot().
    void setShowNodes(bool show);
    bool showNodes() const { return m_showNodes; }
    // true - строки секций созданы заново (отбор applyFilter нужно применить ещё раз).
    bool setNodeSections(const QList<NodeSection> &sections);
    // Корень локальных хостов: секция «Эта машина» или корень модели.
    QStandardItem *localRoot() const;
    // Элемент принадлежит удалённой ноде (секция, её папка или хост).
    bool isRemoteItem(const QStandardItem *item) const;

signals:
    void treeEdited();
    void checkedChanged();
    void editHostRequested(const QString &iid);
    void addDeviceRequested(const QStringList &folderPath);
    void addRangeRequested(const QStringList &folderPath);
    void nodeRefreshRequested(const QString &nodeIid);
    void nodeHideRequested(const QString &nodeIid);
    void nodeRemoveRequested(const QString &nodeIid);
    void nodeHostEditRequested(const QString &nodeIid, const QJsonObject &host);
    void nodeHostDeleteRequested(const QString &nodeIid, const QJsonObject &host);

protected:
    void showEvent(QShowEvent *event) override;
    void startDrag(Qt::DropActions supportedActions) override;
    void dropEvent(QDropEvent *event) override;
    void dragEnterEvent(QDragEnterEvent *event) override;
    void dragMoveEvent(QDragMoveEvent *event) override;
    void contextMenuEvent(QContextMenuEvent *event) override;

private:
    QStandardItem *makeFolder(const QString &name) const;
    QStandardItem *makeHost(const QJsonObject &host) const;
    // Строка модели: в режиме колонок к элементу добавляются ячейки колонок.
    QList<QStandardItem *> fullRow(QStandardItem *item) const;
    void fillHostCells(const QList<QStandardItem *> &cells, const QJsonObject &host) const;
    void applyColumnHeaders();
    void onCellChanged(QStandardItem *item);
    void appendNodes(QStandardItem *parent, const QJsonArray &nodes, const QSet<QString> &checkedIids,
                     const QSet<QString> &checkedFolders, const QStringList &path);
    QJsonArray serialize(const QStandardItem *parent) const;
    void collectChecked(const QStandardItem *parent, const QStringList &path, QList<CheckedHost> &out) const;
    void onItemChanged(QStandardItem *item);
    void updateParentCheck(QStandardItem *parent);
    void refreshHostIcon(QStandardItem *item);
    bool filterItem(QStandardItem *item, const QString &needle);
    QStandardItem *currentTargetGroup() const;
    void sortRecursive(QStandardItem *group);
    QList<QStandardItem *> selectedTopItems() const;
    QStandardItem *makeSection(const QString &nodeIid, const QString &name, bool online) const;
    void appendRemote(QStandardItem *parent, const QString &nodeIid, const QJsonArray &nodes,
                      const QSet<QString> &checkedIids);
    void rebuildSections(const QSet<QString> &checkedIids);
    void nodeContextMenu(QStandardItem *item, const QPoint &globalPos);
    void setSubtreeChecked(QStandardItem *parent, bool checked);
    void rememberSections(bool withLocal);
    // Папки ноды внутри элемента на всех уровнях и их ключи для m_expandedNodeFolders.
    void walkNodeFolders(QStandardItem *parent,
                         const std::function<void(QStandardItem *, const QString &)> &visit) const;

    QStandardItemModel *m_model;
    QHash<QString, bool> m_statuses;
    HostIconProvider m_iconProvider;
    HostFilter m_hostFilter;
    bool m_cascading = false;
    // Идёт перенос перетаскиванием (сброс и удаление исходных строк): строки модели ещё не
    // согласованы, отметки и сохранение - после него (m_moved: сброс состоялся).
    bool m_moving = false;
    bool m_moved = false;
    int m_sshPort = 22;
    bool m_columns = false;
    bool m_readOnly = false;
    bool m_single = false;
    QString m_singleIid;
    CoreData *m_data = nullptr;
    bool m_showNodes = false;
    QStandardItem *m_localSection = nullptr;
    QList<NodeSection> m_sections;
    // Секции, раскрытые пользователем (iid ноды, «local» - «Эта машина»); новые - свёрнуты.
    QSet<QString> m_expandedSections;
    // Раскрытые папки нод: «iid ноды/путь папки».
    QSet<QString> m_expandedNodeFolders;
};

} // namespace dno
