#include "ui/main/devicetree.h"
#include "ui/common/combodelegate.h"
#include "ui/common/radioindicator.h"

#include "ui/common/coredata.h"
#include "ui/hosts/hostparsing.h"
#include "ui/common/icons.h"
#include "ui/common/naturalsort.h"
#include "ui/common/pending.h"

#include <QComboBox>
#include <QContextMenuEvent>
#include <QStyledItemDelegate>
#include <QUuid>
#include <QFile>
#include <QMimeData>
#include <QUrl>
#include <QHeaderView>
#include <QInputDialog>
#include <QJsonDocument>
#include <QMenu>
#include <QMessageBox>

#include <algorithm>
#include <functional>

namespace dno {

namespace {

constexpr const char *FolderKind = "folder";
constexpr const char *HostKind = "host";
constexpr const char *NodeKind = "node";
// Секция локальных хостов при включённых нодах.
constexpr const char *LocalNode = "local";
const QString LocalNodeName = QStringLiteral("Эта машина");
constexpr QChar RefSeparator = QLatin1Char('@');

bool isFolder(const QStandardItem *item)
{
    return item && item->data(DeviceTreeView::KindRole).toString() == QLatin1String(FolderKind);
}

bool isSection(const QStandardItem *item)
{
    return item && item->data(DeviceTreeView::KindRole).toString() == QLatin1String(NodeKind);
}

// Папка или секция ноды: в них есть дочерние элементы.
bool isContainer(const QStandardItem *item)
{
    return isFolder(item) || isSection(item);
}

QJsonObject hostJson(const QStandardItem *item)
{
    return QJsonDocument::fromJson(item->data(DeviceTreeView::HostJsonRole).toByteArray()).object();
}

const QString InheritLabel = QStringLiteral("(наследовать)");

} // namespace

QString nodeHostRef(const QString &nodeIid, const QString &hostIid)
{
    return hostIid + RefSeparator + nodeIid;
}

QString nodeOfRef(const QString &iid)
{
    const qsizetype at = iid.lastIndexOf(RefSeparator);
    return at > 0 && at < iid.size() - 1 ? iid.mid(at + 1) : QString();
}

DeviceTreeView::DeviceTreeView(QWidget *parent) : QTreeView(parent), m_model(new QStandardItemModel(this))
{
    setModel(m_model);
    setHeaderHidden(true);
    setSelectionMode(QAbstractItemView::ExtendedSelection);
    setDragEnabled(true);
    setAcceptDrops(true);
    setDropIndicatorShown(true);
    setDragDropMode(QAbstractItemView::InternalMove);
    setDefaultDropAction(Qt::MoveAction);
    setEditTriggers(QAbstractItemView::NoEditTriggers);
    setUniformRowHeights(true);
    connect(m_model, &QStandardItemModel::itemChanged, this, &DeviceTreeView::onItemChanged);
    connect(this, &QTreeView::doubleClicked, this, [this](const QModelIndex &index) {
        if (m_readOnly)
            return;
        // В режиме колонок ячейки адреса, учётных данных, sudo и MAC правятся на месте.
        if (m_columns && index.column() != NameColumn)
            return;
        QStandardItem *item = m_model->itemFromIndex(index.siblingAtColumn(0));
        if (!item || isSection(item))
            return;
        if (isRemoteItem(item)) {
            // Хост ноды правится на ноде; папки ноды не переименовываются.
            if (!isFolder(item))
                emit nodeHostEditRequested(item->data(NodeRole).toString(), hostJson(item));
            return;
        }
        if (isFolder(item))
            renameFolder(item);
        else
            emit editHostRequested(item->data(IidRole).toString());
    });
}

// --- Построение ------------------------------------------------------------------------------

void DeviceTreeView::setColumnsMode(CoreData *data)
{
    m_columns = true;
    m_data = data;
    setHeaderHidden(false);
    setEditTriggers(QAbstractItemView::DoubleClicked | QAbstractItemView::EditKeyPressed);
    // «Данные для входа»: пусто - наследовать учётные данные по умолчанию (удалённые - тоже «наследовать»).
    auto *credentials = new ComboBoxDelegate(CredentialRole, [data](const QModelIndex &) {
        QList<ComboBoxDelegate::Choice> choices{{QString(), InheritLabel}};
        if (data) {
            for (const QJsonValue &value : data->credentials()) {
                const QJsonObject item = value.toObject();
                choices.append({item.value(QStringLiteral("iid")).toString(),
                                CoreData::credentialLabel(item, QStringLiteral("(без имени)"))});
            }
        }
        return choices;
    }, this);
    credentials->setWritesText(true);
    // «Sudo»: «Авто» - sudo при входе не под root, «Нет» - хост без повышения прав.
    auto *sudo = new ComboBoxDelegate(SudoRole, [](const QModelIndex &) {
        return QList<ComboBoxDelegate::Choice>{{QString(), QStringLiteral("Авто")}, {QStringLiteral("no"), QStringLiteral("Нет")}};
    }, this);
    sudo->setWritesText(true);
    sudo->setEditorToolTip(QStringLiteral("Авто - при входе не под root команды выполняются через sudo.\n"
                                          "Нет - хост не повышает права (учётка без прав sudo)."));
    for (ComboBoxDelegate *delegate : {credentials, sudo}) {
        delegate->openOnClick(this, [this] { return !m_readOnly; });
        // Ячейка выглядит полем со списком, только когда её можно править.
        delegate->setCellFilter([this](const QModelIndex &index) { return !m_readOnly && (index.flags() & Qt::ItemIsEditable); });
    }
    setItemDelegateForColumn(CredentialColumn, credentials);
    setItemDelegateForColumn(SudoColumn, sudo);
    applyColumnHeaders();
}

void DeviceTreeView::applyColumnHeaders()
{
    if (!m_columns)
        return;
    m_model->setColumnCount(ColumnCount);
    m_model->setHorizontalHeaderLabels({QStringLiteral("Имя"), QStringLiteral("Адрес"), QStringLiteral("Данные для входа"),
                                        QStringLiteral("Sudo"), QStringLiteral("MAC")});
    header()->setStretchLastSection(false);
    for (int column = 0; column < ColumnCount; ++column)
        header()->setSectionResizeMode(column, QHeaderView::Interactive);
}

void DeviceTreeView::showEvent(QShowEvent *event)
{
    QTreeView::showEvent(event);
    if (m_columns) {
        static const int widths[ColumnCount] = {180, 100, 140, 80, 140};
        for (int column = 0; column < ColumnCount; ++column)
            header()->resizeSection(column, widths[column]);
    }
}

QString DeviceTreeView::credentialLabel(const QString &iid) const
{
    if (iid.isEmpty())
        return InheritLabel;
    if (m_data) {
        if (const std::optional<QJsonObject> item = m_data->credential(iid))
            return CoreData::credentialLabel(*item, QStringLiteral("(без имени)"));
    }
    return QStringLiteral("(учётные данные не найдены)");
}

void DeviceTreeView::fillHostCells(const QList<QStandardItem *> &cells, const QJsonObject &host) const
{
    cells[HostColumn]->setText(host.value(QStringLiteral("host")).toString());
    const QString credential = host.value(QStringLiteral("credential_iid")).toString();
    cells[CredentialColumn]->setData(credential, CredentialRole);
    cells[CredentialColumn]->setText(credentialLabel(credential));
    const bool noSudo = host.value(QStringLiteral("use_sudo")).isBool() && !host.value(QStringLiteral("use_sudo")).toBool();
    cells[SudoColumn]->setData(noSudo ? QStringLiteral("no") : QString(), SudoRole);
    cells[SudoColumn]->setText(noSudo ? QStringLiteral("Нет") : QStringLiteral("Авто"));
    cells[MacColumn]->setText(host.value(QStringLiteral("mac_address")).toString());
}

QList<QStandardItem *> DeviceTreeView::fullRow(QStandardItem *item) const
{
    QList<QStandardItem *> row{item};
    if (!m_columns)
        return row;
    const bool folder = isFolder(item);
    for (int column = 1; column < ColumnCount; ++column) {
        auto *cell = new QStandardItem;
        cell->setEditable(!folder);
        cell->setDropEnabled(false);
        row.append(cell);
    }
    if (!folder)
        fillHostCells(row, hostJson(item));
    return row;
}

void DeviceTreeView::onCellChanged(QStandardItem *item)
{
    // Правка ячейки колонки - в данные хоста (элемент колонки 0).
    QStandardItem *parent = item->parent() ? item->parent() : m_model->invisibleRootItem();
    QStandardItem *first = parent->child(item->row(), 0);
    if (!first || isFolder(first))
        return;
    QJsonObject host = hostJson(first);
    const QString text = item->text().trimmed();
    auto setOrRemove = [&host](const QString &key, const QJsonValue &value, bool remove) {
        if (remove)
            host.remove(key);
        else
            host.insert(key, value);
    };
    switch (item->column()) {
    case HostColumn:
        setOrRemove(QStringLiteral("host"), text, false);
        break;
    case CredentialColumn: {
        const QString iid = item->data(CredentialRole).toString();
        setOrRemove(QStringLiteral("credential_iid"), iid, iid.isEmpty());
        break;
    }
    case SudoColumn: {
        const bool no = item->data(SudoRole).toString() == QLatin1String("no");
        setOrRemove(QStringLiteral("use_sudo"), false, !no);
        break;
    }
    case MacColumn:
        setOrRemove(QStringLiteral("mac_address"), text, text.isEmpty());
        break;
    default:
        return;
    }
    first->setData(QJsonDocument(host).toJson(QJsonDocument::Compact), HostJsonRole);
    emit treeEdited();
}

void DeviceTreeView::refreshCredentialLabels()
{
    if (!m_columns)
        return;
    const bool wasCascading = m_cascading;
    m_cascading = true;
    std::function<void(QStandardItem *)> walk = [&](QStandardItem *parent) {
        for (int row = 0; row < parent->rowCount(); ++row) {
            QStandardItem *first = parent->child(row, 0);
            if (isFolder(first)) {
                walk(first);
            } else if (QStandardItem *cell = parent->child(row, CredentialColumn)) {
                cell->setText(credentialLabel(cell->data(CredentialRole).toString()));
            }
        }
    };
    walk(m_model->invisibleRootItem());
    m_cascading = wasCascading;
}

QStandardItem *DeviceTreeView::hostItem(const QString &iid) const
{
    std::function<QStandardItem *(QStandardItem *)> walk = [&](QStandardItem *parent) -> QStandardItem * {
        for (int row = 0; row < parent->rowCount(); ++row) {
            QStandardItem *child = parent->child(row);
            if (isContainer(child)) {
                if (QStandardItem *found = walk(child))
                    return found;
            } else if (child->data(IidRole).toString() == iid) {
                return child;
            }
        }
        return nullptr;
    };
    return iid.isEmpty() ? nullptr : walk(m_model->invisibleRootItem());
}

void DeviceTreeView::updateHost(const QString &iid, const QJsonObject &values)
{
    QStandardItem *item = hostItem(iid);
    if (!item)
        return;
    QJsonObject host = values;
    host.insert(QStringLiteral("iid"), iid);
    const bool wasCascading = m_cascading;
    m_cascading = true;
    QString name = host.value(QStringLiteral("name")).toString();
    item->setText(name.isEmpty() ? host.value(QStringLiteral("host")).toString() : name);
    item->setData(QJsonDocument(host).toJson(QJsonDocument::Compact), HostJsonRole);
    if (m_columns) {
        QStandardItem *parent = item->parent() ? item->parent() : m_model->invisibleRootItem();
        QList<QStandardItem *> cells;
        for (int column = 0; column < ColumnCount; ++column)
            cells.append(parent->child(item->row(), column));
        fillHostCells(cells, host);
    }
    m_cascading = wasCascading;
    emit treeEdited();
}

QStandardItem *DeviceTreeView::makeFolder(const QString &name) const
{
    auto *item = new QStandardItem(icons::icon(QStringLiteral("folder")), name);
    item->setData(QLatin1String(FolderKind), KindRole);
    item->setCheckable(!m_columns && !m_single);
    item->setAutoTristate(false);
    item->setEditable(false);
    item->setFlags(item->flags() | Qt::ItemIsDragEnabled | Qt::ItemIsDropEnabled);
    return item;
}

QStandardItem *DeviceTreeView::makeHost(const QJsonObject &source) const
{
    QJsonObject host = source;
    // В мастере новые хосты сразу получают iid: по нему их находят окно хоста и ячейки.
    if (m_columns && host.value(QStringLiteral("iid")).toString().isEmpty())
        host.insert(QStringLiteral("iid"), QUuid::createUuid().toString(QUuid::Id128));
    QString name = host.value(QStringLiteral("name")).toString();
    if (name.isEmpty())
        name = host.value(QStringLiteral("host")).toString();
    auto *item = new QStandardItem(icons::icon(QStringLiteral("default")), name);
    item->setData(QLatin1String(HostKind), KindRole);
    item->setData(host.value(QStringLiteral("iid")).toString(), IidRole);
    item->setData(QJsonDocument(host).toJson(QJsonDocument::Compact), HostJsonRole);
    item->setCheckable(!m_columns);
    item->setEditable(false);
    // На хост сбрасывать нельзя: только в папку или корень.
    item->setFlags((item->flags() | Qt::ItemIsDragEnabled) & ~Qt::ItemIsDropEnabled);
    return item;
}

void DeviceTreeView::loadSnapshot(const QJsonArray &tree)
{
    // Отметки и раскрытые папки переживают перечитывание дерева.
    QSet<QString> checkedIids;
    for (const CheckedHost &host : checkedHosts())
        checkedIids.insert(host.iid);
    QSet<QString> checkedFolders;
    std::function<void(QStandardItem *)> walk = [&](QStandardItem *parent) {
        for (int row = 0; row < parent->rowCount(); ++row) {
            QStandardItem *child = parent->child(row);
            if (isFolder(child)) {
                if (child->checkState() == Qt::Checked && child->rowCount() == 0)
                    checkedFolders.insert(pathOf(child).join(QLatin1Char('/')));
                walk(child);
            }
        }
    };
    walk(localRoot());
    const QStringList expanded = expandedPaths();
    rememberSections(true);

    m_cascading = true;
    m_model->clear();
    m_localSection = nullptr;
    applyColumnHeaders();
    if (m_showNodes && !m_columns) {
        m_localSection = makeSection(QLatin1String(LocalNode), LocalNodeName, true);
        m_model->invisibleRootItem()->appendRow(m_localSection);
    }
    appendNodes(localRoot(), tree, checkedIids, checkedFolders, {});
    rebuildSections(checkedIids);
    m_cascading = false;
    if (m_localSection && m_expandedSections.contains(QLatin1String(LocalNode)))
        setExpanded(m_localSection->index(), true);
    setExpandedPaths(expanded);
}

void DeviceTreeView::appendNodes(QStandardItem *parent, const QJsonArray &nodes, const QSet<QString> &checkedIids,
                                 const QSet<QString> &checkedFolders, const QStringList &path)
{
    for (const QJsonValue &value : nodes) {
        const QJsonObject node = value.toObject();
        if (node.value(QStringLiteral("kind")).toString() == QLatin1String(FolderKind)) {
            const QString name = node.value(QStringLiteral("name")).toString();
            QStandardItem *folder = makeFolder(name);
            parent->appendRow(fullRow(folder));
            const QStringList folderPath = path + QStringList{name};
            appendNodes(folder, node.value(QStringLiteral("children")).toArray(), checkedIids, checkedFolders,
                        folderPath);
            if (folder->rowCount() == 0 && checkedFolders.contains(folderPath.join(QLatin1Char('/'))))
                folder->setCheckState(Qt::Checked);
            updateParentCheck(folder);
        } else {
            QStandardItem *host = makeHost(node.value(QStringLiteral("host")).toObject());
            if (!m_columns && checkedIids.contains(host->data(IidRole).toString()))
                host->setCheckState(Qt::Checked);
            parent->appendRow(fullRow(host));
            refreshHostIcon(host);
        }
    }
}

QJsonArray DeviceTreeView::toApiTree() const
{
    return serialize(localRoot());
}

QJsonArray DeviceTreeView::serialize(const QStandardItem *parent) const
{
    QJsonArray out;
    for (int row = 0; row < parent->rowCount(); ++row) {
        const QStandardItem *child = parent->child(row);
        if (!child)
            continue;
        if (isFolder(child)) {
            out.append(QJsonObject{{QStringLiteral("kind"), QLatin1String(FolderKind)},
                                   {QStringLiteral("name"), child->text()},
                                   {QStringLiteral("children"), serialize(child)}});
        } else {
            out.append(QJsonObject{{QStringLiteral("kind"), QLatin1String(HostKind)},
                                   {QStringLiteral("host"), hostJson(child)}});
        }
    }
    return out;
}

QList<CheckedHost> DeviceTreeView::checkedHosts() const
{
    QList<CheckedHost> out;
    collectChecked(m_model->invisibleRootItem(), {}, out);
    return out;
}

void DeviceTreeView::collectChecked(const QStandardItem *parent, const QStringList &path,
                                    QList<CheckedHost> &out) const
{
    for (int row = 0; row < parent->rowCount(); ++row) {
        const QStandardItem *child = parent->child(row);
        if (!child)
            continue;
        if (isSection(child)) {
            // Категория списка: у локальных хостов - путь внутри «Эта машина», у хостов
            // ноды - «Нода: имя» и путь внутри неё.
            collectChecked(child, isRemoteItem(child) ? QStringList{QStringLiteral("Нода: %1").arg(child->text())} : QStringList(),
                           out);
        } else if (isFolder(child)) {
            collectChecked(child, path + QStringList{child->text()}, out);
        } else if (child->checkState() == Qt::Checked) {
            // Хост в корне секции «Эта машина» - категория «Эта машина».
            out.append({child->data(IidRole).toString(), hostJson(child),
                        path.isEmpty() && isSection(parent) ? QStringList{LocalNodeName} : path});
        }
    }
}

QHash<QString, QString> DeviceTreeView::hostPaths() const
{
    QHash<QString, QString> paths;
    std::function<void(const QStandardItem *, const QStringList &)> collect = [&](const QStandardItem *parent,
                                                                                const QStringList &parts) {
        for (int row = 0; row < parent->rowCount(); ++row) {
            const QStandardItem *child = parent->child(row);
            if (!child)
                continue;
            const QStringList current = parts + QStringList{child->text()};
            if (!isContainer(child))
                paths.insert(child->data(IidRole).toString(), current.join(QStringLiteral(" → ")));
            collect(child, current);
        }
    };
    collect(m_model->invisibleRootItem(), {});
    return paths;
}

QStringList DeviceTreeView::pathOf(const QStandardItem *item) const
{
    QStringList path;
    for (const QStandardItem *it = item; it; it = it->parent()) {
        if (isFolder(it))
            path.prepend(it->text());
    }
    return path;
}

QStandardItem *DeviceTreeView::folderByPath(const QStringList &path) const
{
    QStandardItem *parent = localRoot();
    for (const QString &name : path) {
        QStandardItem *found = nullptr;
        for (int row = 0; row < parent->rowCount(); ++row) {
            QStandardItem *child = parent->child(row);
            if (isFolder(child) && child->text() == name) {
                found = child;
                break;
            }
        }
        if (!found)
            return nullptr;
        parent = found;
    }
    return parent;
}

QStringList DeviceTreeView::expandedPaths() const
{
    QStringList paths;
    std::function<void(QStandardItem *)> walk = [&](QStandardItem *parent) {
        for (int row = 0; row < parent->rowCount(); ++row) {
            QStandardItem *child = parent->child(row);
            if (isFolder(child)) {
                if (isExpanded(child->index()))
                    paths.append(pathOf(child).join(QLatin1Char('/')));
                walk(child);
            }
        }
    };
    // Только локальные папки: вид окна общий с dno-tool, секции нод в нём не хранятся.
    walk(localRoot());
    return paths;
}

void DeviceTreeView::setExpandedPaths(const QStringList &paths)
{
    for (const QString &path : paths) {
        if (QStandardItem *folder = folderByPath(path.split(QLatin1Char('/'))))
            if (folder != localRoot())
                setExpanded(folder->index(), true);
    }
}

// --- Отметки ---------------------------------------------------------------------------------

void DeviceTreeView::onItemChanged(QStandardItem *item)
{
    // Во время переноса модель вставляет пустые строки и заполняет их по одной: обработчики
    // checkedChanged обошли бы дерево с пустыми строками. Всё пересчитывает finishMove.
    if (m_cascading || m_moving)
        return;
    if (m_columns) {
        if (item->column() != NameColumn)
            onCellChanged(item);
        return;
    }
    if (m_single) {
        if (item->column() != NameColumn || isFolder(item) || isSection(item) || !item->isCheckable())
            return;
        const QString iid = item->data(IidRole).toString();
        m_cascading = true;
        if (item->checkState() == Qt::Checked && iid != m_singleIid) {
            // Новая отметка снимает прежнюю.
            std::function<void(QStandardItem *)> clear = [&](QStandardItem *parent) {
                for (int row = 0; row < parent->rowCount(); ++row) {
                    QStandardItem *child = parent->child(row);
                    if (!child)
                        continue;
                    if (child != item && !isFolder(child) && !isSection(child) && child->checkState() != Qt::Unchecked)
                        child->setCheckState(Qt::Unchecked);
                    clear(child);
                }
            };
            clear(m_model->invisibleRootItem());
            m_singleIid = iid;
        } else if (item->checkState() != Qt::Checked && iid == m_singleIid) {
            // Радиокнопку не снимают повторным щелчком.
            item->setCheckState(Qt::Checked);
            m_cascading = false;
            return;
        }
        m_cascading = false;
        emit checkedChanged();
        return;
    }
    m_cascading = true;
    const Qt::CheckState state = item->checkState();
    if (isFolder(item) && state != Qt::PartiallyChecked) {
        // Каскад вниз: папка отмечает или снимает всех потомков, кроме выключенных (их отметку
        // окно держит само, например источник в списке целей).
        std::function<void(QStandardItem *)> down = [&](QStandardItem *parent) {
            for (int row = 0; row < parent->rowCount(); ++row) {
                QStandardItem *child = parent->child(row);
                if (!child || !child->isEnabled())
                    continue;
                child->setCheckState(state);
                if (!isFolder(child))
                    refreshHostIcon(child);
                down(child);
            }
        };
        down(item);
    }
    if (!isFolder(item))
        refreshHostIcon(item);
    for (QStandardItem *parent = item->parent(); parent; parent = parent->parent())
        updateParentCheck(parent);
    m_cascading = false;
    emit checkedChanged();
}

void DeviceTreeView::updateParentCheck(QStandardItem *parent)
{
    // В режиме колонок отметок нет: состояние флажка сделало бы его видимым.
    if (m_columns || m_single || !parent || parent->rowCount() == 0 || isSection(parent))
        return;
    int checked = 0;
    int counted = 0;
    bool partial = false;
    for (int row = 0; row < parent->rowCount(); ++row) {
        // Сброс нескольких строк сначала вставляет пустые строки, затем заполняет их по одной:
        // пока строка пуста, состояние папки посчитается при заполнении последней.
        const QStandardItem *child = parent->child(row);
        if (!child)
            return;
        // Выключенный элемент папка не отмечает и не снимает: он не мешает снять отметку папки.
        if (!child->isEnabled())
            continue;
        ++counted;
        const Qt::CheckState state = child->checkState();
        if (state == Qt::Checked)
            ++checked;
        else if (state == Qt::PartiallyChecked)
            partial = true;
    }
    const bool wasCascading = m_cascading;
    m_cascading = true;
    if (counted > 0 && checked == counted)
        parent->setCheckState(Qt::Checked);
    else if (checked == 0 && !partial)
        parent->setCheckState(Qt::Unchecked);
    else
        parent->setCheckState(Qt::PartiallyChecked);
    m_cascading = wasCascading;
}

void DeviceTreeView::setAllChecked(bool checked)
{
    QStandardItem *root = m_model->invisibleRootItem();
    m_cascading = true;
    std::function<void(QStandardItem *)> walk = [&](QStandardItem *parent) {
        for (int row = 0; row < parent->rowCount(); ++row) {
            QStandardItem *child = parent->child(row);
            if (!isSection(child))
                child->setCheckState(checked ? Qt::Checked : Qt::Unchecked);
            if (!isContainer(child))
                refreshHostIcon(child);
            walk(child);
        }
    };
    walk(root);
    m_cascading = false;
    emit checkedChanged();
}

void DeviceTreeView::setStatuses(const QHash<QString, bool> &statuses)
{
    m_statuses = statuses;
    std::function<void(QStandardItem *)> walk = [&](QStandardItem *parent) {
        for (int row = 0; row < parent->rowCount(); ++row) {
            QStandardItem *child = parent->child(row);
            if (isContainer(child))
                walk(child);
            else
                refreshHostIcon(child);
        }
    };
    const bool wasCascading = m_cascading;
    m_cascading = true;
    walk(m_model->invisibleRootItem());
    m_cascading = wasCascading;
}

void DeviceTreeView::refreshHostIcon(QStandardItem *item)
{
    if (item->column() != NameColumn)
        return;
    // Снятая отметка - иконка default; отмеченный - online/offline. Свой значок окна - важнее.
    QString key = QStringLiteral("default");
    QIcon custom;
    if (m_iconProvider) {
        const QPair<QString, QIcon> own = m_iconProvider(item->data(IidRole).toString(), item->checkState() == Qt::Checked);
        if (!own.first.isEmpty()) {
            key = QStringLiteral("custom:") + own.first;
            custom = own.second;
        }
    }
    if (custom.isNull() && item->checkState() == Qt::Checked) {
        const auto it = m_statuses.constFind(item->data(IidRole).toString());
        if (it != m_statuses.cend())
            key = *it ? QStringLiteral("online") : QStringLiteral("offline");
    }
    if (item->data(Qt::UserRole + 100).toString() == key)
        return;
    const bool wasCascading = m_cascading;
    m_cascading = true;
    item->setIcon(custom.isNull() ? icons::icon(key) : custom);
    item->setData(key, Qt::UserRole + 100);
    m_cascading = wasCascading;
}

// --- Фильтр ----------------------------------------------------------------------------------

void DeviceTreeView::applyFilter(const QString &text)
{
    const QString needle = text.trimmed().toLower();
    QStandardItem *root = m_model->invisibleRootItem();
    for (int row = 0; row < root->rowCount(); ++row)
        filterItem(root->child(row), needle);
}

bool DeviceTreeView::filterItem(QStandardItem *item, const QString &needle)
{
    bool visible;
    if (isContainer(item)) {
        bool anyChild = false;
        for (int row = 0; row < item->rowCount(); ++row)
            anyChild = filterItem(item->child(row), needle) || anyChild;
        visible = anyChild || (!m_hostFilter && (needle.isEmpty() || item->text().toLower().contains(needle)));
        if ((!needle.isEmpty() || m_hostFilter) && anyChild)
            setExpanded(item->index(), true);
    } else {
        const QJsonObject host = hostJson(item);
        visible = (needle.isEmpty() || item->text().toLower().contains(needle)
                   || host.value(QStringLiteral("host")).toString().toLower().contains(needle))
                  && (!m_hostFilter || m_hostFilter(item->data(IidRole).toString(), host));
    }
    const QModelIndex index = item->index();
    setRowHidden(index.row(), index.parent(), !visible);
    return visible;
}

// --- Правка структуры ------------------------------------------------------------------------

QStandardItem *DeviceTreeView::currentTargetGroup() const
{
    QStandardItem *item = m_model->itemFromIndex(currentIndex());
    // Новые папки и хосты - только среди локальных хостов.
    if (!item || isSection(item) || isRemoteItem(item))
        return localRoot();
    if (isFolder(item))
        return item;
    return item->parent() ? item->parent() : localRoot();
}

void DeviceTreeView::addFolderToCurrent()
{
    QStandardItem *target = currentTargetGroup();
    bool ok = false;
    const QString name = QInputDialog::getText(this, QStringLiteral("Новая папка"), QStringLiteral("Введите имя папки:"),
                                               QLineEdit::Normal, QStringLiteral("Новая папка"), &ok);
    if (!ok || name.isEmpty())
        return;
    for (int row = 0; row < target->rowCount(); ++row) {
        if (isFolder(target->child(row)) && target->child(row)->text() == name) {
            QMessageBox::warning(this, QStringLiteral("Новая папка"),
                                 QStringLiteral("Папка «%1» уже существует").arg(name));
            return;
        }
    }
    target->appendRow(fullRow(makeFolder(name)));
    if (target != m_model->invisibleRootItem())
        setExpanded(target->index(), true);
    emit treeEdited();
}

void DeviceTreeView::renameFolder(QStandardItem *item)
{
    if (!isFolder(item))
        return;
    bool ok = false;
    const QString name =
        QInputDialog::getText(this, QStringLiteral("Переименовать папку"), QStringLiteral("Введите новое имя папки:"),
                              QLineEdit::Normal, item->text(), &ok);
    if (!ok || name.isEmpty() || name == item->text())
        return;
    QStandardItem *parent = item->parent() ? item->parent() : m_model->invisibleRootItem();
    for (int row = 0; row < parent->rowCount(); ++row) {
        if (parent->child(row) != item && isFolder(parent->child(row)) && parent->child(row)->text() == name) {
            QMessageBox::warning(this, QStringLiteral("Переименовать папку"),
                                 QStringLiteral("Папка «%1» уже существует").arg(name));
            return;
        }
    }
    item->setText(name);
    emit treeEdited();
}

void DeviceTreeView::sortCurrentGroup()
{
    QStandardItem *group = currentTargetGroup();
    if (group->rowCount() < 2)
        return;
    // Папки раньше устройств, естественный порядок без учёта регистра.
    // Папки раньше хостов, естественный порядок имени
    // (у хоста - поле name, у папки - её имя).
    QList<QList<QStandardItem *>> rows;
    while (group->rowCount() > 0)
        rows.append(group->takeRow(0));
    const auto key = [](const QStandardItem *item) {
        return isFolder(item) ? item->text() : hostJson(item).value(QStringLiteral("name")).toString();
    };
    std::stable_sort(rows.begin(), rows.end(), [&key](const auto &a, const auto &b) {
        const bool fa = isFolder(a.first()), fb = isFolder(b.first());
        if (fa != fb)
            return fa;
        return naturalLess(key(a.first()), key(b.first()));
    });
    for (const auto &row : rows)
        group->appendRow(row);
    emit treeEdited();
}

QList<QStandardItem *> DeviceTreeView::selectedTopItems() const
{
    QList<QStandardItem *> items;
    for (const QModelIndex &index : selectionModel()->selectedRows()) {
        if (QStandardItem *item = m_model->itemFromIndex(index))
            items.append(item);
    }
    // Потомки выбранных папок удаляются вместе с ними.
    QList<QStandardItem *> top;
    for (QStandardItem *item : items) {
        bool nested = false;
        for (QStandardItem *p = item->parent(); p && !nested; p = p->parent())
            nested = items.contains(p);
        if (!nested)
            top.append(item);
    }
    return top;
}

void DeviceTreeView::deleteSelected()
{
    // Секции и элементы удалённых нод здесь не удаляются (хост ноды - через меню ноды).
    QList<QStandardItem *> items;
    for (QStandardItem *item : selectedTopItems()) {
        if (!isSection(item) && !isRemoteItem(item))
            items.append(item);
    }
    if (items.isEmpty())
        return;
    const auto answer = QMessageBox::question(
        this, QStringLiteral("Удаление элементов"),
        QStringLiteral("Вы уверены, что хотите удалить %1 элемент(ов)?").arg(items.size()),
        QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
    if (answer != QMessageBox::Yes)
        return;
    QList<QPair<QStandardItem *, int>> rows;
    for (QStandardItem *item : items)
        rows.append({item->parent() ? item->parent() : m_model->invisibleRootItem(), item->row()});
    if (rows.isEmpty())
        return;
    std::sort(rows.begin(), rows.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
    for (const auto &[parent, row] : rows)
        parent->removeRow(row);
    emit checkedChanged();
    emit treeEdited();
}

QStandardItem *DeviceTreeView::targetGroupAt(const QPoint &pos) const
{
    // Папка под курсором, папка хоста под курсором, иначе корень.
    QStandardItem *item = m_model->itemFromIndex(indexAt(pos));
    if (!item || isSection(item) || isRemoteItem(item))
        return localRoot();
    if (isFolder(item))
        return item;
    if (item->parent())
        return item->parent();
    return localRoot();
}

bool DeviceTreeView::hasHostsWithoutIid() const
{
    std::function<bool(const QStandardItem *)> walk = [&](const QStandardItem *parent) {
        for (int row = 0; row < parent->rowCount(); ++row) {
            const QStandardItem *child = parent->child(row);
            if (isFolder(child) ? walk(child) : child->data(IidRole).toString().isEmpty())
                return true;
        }
        return false;
    };
    return walk(localRoot());
}

void DeviceTreeView::appendHosts(const QStringList &folderPath, const QList<QJsonObject> &hosts)
{
    QStandardItem *target = folderPath.isEmpty() ? localRoot() : folderByPath(folderPath);
    if (!target || hosts.isEmpty())
        return;
    for (const QJsonObject &host : hosts)
        target->appendRow(fullRow(makeHost(host)));
    if (target != m_model->invisibleRootItem())
        setExpanded(target->index(), true);
    emit treeEdited();
}

void DeviceTreeView::appendHostsTo(QStandardItem *target, const QList<QJsonObject> &hosts)
{
    if (!target || hosts.isEmpty())
        return;
    for (const QJsonObject &host : hosts)
        target->appendRow(fullRow(makeHost(host)));
    // Целевая папка раскрывается и показывается, остальное дерево не меняется.
    if (target != m_model->invisibleRootItem()) {
        setExpanded(target->index(), true);
        scrollTo(target->index());
    }
    emit treeEdited();
}

QStandardItem *DeviceTreeView::importTargetFolder() const
{
    const QModelIndexList indexes = selectedIndexes();
    if (!indexes.isEmpty()) {
        QStandardItem *item = m_model->itemFromIndex(indexes.first());
        if (isFolder(item) && !isRemoteItem(item))
            return item;
    }
    return localRoot();
}

QList<DeviceTreeView::HostEntry> DeviceTreeView::allHosts() const
{
    QList<HostEntry> out;
    std::function<void(const QStandardItem *, const QStringList &)> walk = [&](const QStandardItem *parent,
                                                                             const QStringList &path) {
        for (int row = 0; row < parent->rowCount(); ++row) {
            const QStandardItem *child = parent->child(row);
            if (isFolder(child))
                walk(child, path + QStringList{child->text()});
            else if (child)
                out.append({hostJson(child), path});
        }
    };
    walk(localRoot(), {});
    return out;
}

int DeviceTreeView::importText(QStandardItem *target, const QString &text)
{
    int added = 0;
    for (const QString &raw : text.split(QLatin1Char('\n'))) {
        const QString line = raw.trimmed();
        if (line.isEmpty() || line.startsWith(QLatin1Char('#')))
            continue;
        if (const std::optional<QJsonObject> host = parseDeviceLine(line, m_sshPort)) {
            target->appendRow(fullRow(makeHost(*host)));
            ++added;
        }
    }
    return added;
}

void DeviceTreeView::sortRecursive(QStandardItem *group)
{
    // Папки раньше хостов, естественный порядок имени
    // (у хоста - поле name, у папки - её имя).
    QList<QList<QStandardItem *>> rows;
    while (group->rowCount() > 0)
        rows.append(group->takeRow(0));
    const auto key = [](const QStandardItem *item) {
        return isFolder(item) ? item->text() : hostJson(item).value(QStringLiteral("name")).toString();
    };
    std::stable_sort(rows.begin(), rows.end(), [&key](const auto &a, const auto &b) {
        const bool fa = isFolder(a.first()), fb = isFolder(b.first());
        if (fa != fb)
            return fa;
        return naturalLess(key(a.first()), key(b.first()));
    });
    for (const auto &row : rows) {
        group->appendRow(row);
        if (isFolder(row.first()))
            sortRecursive(row.first());
    }
}

void DeviceTreeView::setHostIconProvider(HostIconProvider provider)
{
    m_iconProvider = std::move(provider);
    updateHostIcons();
}

void DeviceTreeView::updateHostIcons()
{
    std::function<void(QStandardItem *)> walk = [&](QStandardItem *parent) {
        for (int row = 0; row < parent->rowCount(); ++row) {
            QStandardItem *child = parent->child(row);
            if (isFolder(child) || isSection(child))
                walk(child);
            else
                refreshHostIcon(child);
        }
    };
    walk(m_model->invisibleRootItem());
}

void DeviceTreeView::refreshIcons()
{
    const bool wasCascading = m_cascading;
    m_cascading = true;
    std::function<void(QStandardItem *)> walk = [&](QStandardItem *parent) {
        for (int row = 0; row < parent->rowCount(); ++row) {
            QStandardItem *child = parent->child(row);
            if (isFolder(child)) {
                child->setIcon(icons::icon(QStringLiteral("folder")));
                walk(child);
            } else if (isSection(child)) {
                bool online = child->data(NodeRole).toString() == QLatin1String(LocalNode);
                for (const NodeSection &section : m_sections)
                    online = online || (section.iid == child->data(NodeRole).toString() && section.online);
                child->setIcon(icons::icon(online ? QStringLiteral("node_online") : QStringLiteral("node_offline")));
                walk(child);
            } else {
                child->setData(QVariant(), Qt::UserRole + 100);
                refreshHostIcon(child);
            }
        }
    };
    walk(m_model->invisibleRootItem());
    m_cascading = wasCascading;
}

void DeviceTreeView::dragEnterEvent(QDragEnterEvent *event)
{
    const QMimeData *mime = event->mimeData();
    if (event->source() != this && (mime->hasUrls() || mime->hasText())) {
        event->setDropAction(Qt::CopyAction);
        event->accept();
        return;
    }
    QTreeView::dragEnterEvent(event);
}

void DeviceTreeView::dragMoveEvent(QDragMoveEvent *event)
{
    if (event->source() != this && (event->mimeData()->hasUrls() || event->mimeData()->hasText())) {
        event->setDropAction(Qt::CopyAction);
        event->accept();
        return;
    }
    QTreeView::dragMoveEvent(event);
}

void DeviceTreeView::startDrag(Qt::DropActions supportedActions)
{
    trimDragSelection();
    // Сброс (вставка строк) и удаление исходных строк идут внутри QTreeView::startDrag; дерево
    // согласовано только после обоих шагов.
    m_moving = true;
    m_moved = false;
    QTreeView::startDrag(supportedActions);
    m_moving = false;
    if (m_moved) {
        m_moved = false;
        finishMove();
    }
}

void DeviceTreeView::trimDragSelection()
{
    // После переноса Qt удаляет все выделенные строки. Потомок выделенной папки переносится вместе
    // с ней (отдельной строкой он стал бы копией хоста, а после удаления папки - удалением чужой
    // строки), а строка, которую переносить нельзя (раздел «Эта машина», хосты и папки нод), не
    // переносится, но была бы удалена.
    QItemSelectionModel *selection = selectionModel();
    const QModelIndexList rows = selection->selectedRows();
    QItemSelection skipped;
    for (const QModelIndex &index : rows) {
        bool skip = !(m_model->flags(index) & Qt::ItemIsDragEnabled);
        for (QModelIndex parent = index.parent(); !skip && parent.isValid(); parent = parent.parent())
            skip = selection->isRowSelected(parent.row(), parent.parent())
                   && (m_model->flags(parent) & Qt::ItemIsDragEnabled);
        if (skip)
            skipped.select(index, index.siblingAtColumn(m_model->columnCount(index.parent()) - 1));
    }
    if (!skipped.isEmpty())
        selection->select(skipped, QItemSelectionModel::Deselect);
}

void DeviceTreeView::finishMove()
{
    // Иконки со своим движком не переживают сериализацию строки при переносе; отметки папок
    // пересчитываются снизу вверх: у папок поменялся состав.
    const bool wasCascading = m_cascading;
    m_cascading = true;
    std::function<void(QStandardItem *)> walk = [&](QStandardItem *parent) {
        for (int row = 0; row < parent->rowCount(); ++row) {
            QStandardItem *child = parent->child(row);
            if (!child)
                continue;
            if (isFolder(child)) {
                child->setIcon(icons::icon(QStringLiteral("folder")));
                walk(child);
                updateParentCheck(child);
            } else if (isSection(child)) {
                walk(child);
            } else {
                child->setData(QVariant(), Qt::UserRole + 100);
                refreshHostIcon(child);
            }
        }
    };
    walk(m_model->invisibleRootItem());
    m_cascading = wasCascading;
    emit treeEdited();
    emit checkedChanged();
}

void DeviceTreeView::dropEvent(QDropEvent *event)
{
    const QMimeData *mime = event->mimeData();
    if (event->source() != this && (mime->hasUrls() || mime->hasText())) {
        // Внешний сброс: .txt-файлы или текст - список хостов.
        event->setDropAction(Qt::CopyAction);
        event->accept();
        QStandardItem *target = targetGroupAt(event->position().toPoint());
        int added = 0;
        if (mime->hasUrls()) {
            int files = 0;
            for (const QUrl &url : mime->urls()) {
                const QString path = url.toLocalFile();
                if (!path.endsWith(QStringLiteral(".txt"), Qt::CaseInsensitive))
                    continue;
                QFile file(path);
                if (file.open(QIODevice::ReadOnly)) {
                    added += importText(target, QString::fromUtf8(file.readAll()));
                    ++files;
                }
            }
            if (files > 0)
                sortRecursive(localRoot());  // после .txt дерево сортируется целиком
        } else {
            added = importText(target, mime->text());
        }
        if (added > 0)
            emit treeEdited();
        return;
    }
    QTreeView::dropEvent(event);
    if (event->isAccepted()) {
        // Исходные строки удалит QTreeView::startDrag после сброса: дальше - там.
        if (m_moving)
            m_moved = true;
        else
            finishMove();
    }
}

// --- Контекстное меню ------------------------------------------------------------------------

void DeviceTreeView::setReadOnly(bool readOnly)
{
    m_readOnly = readOnly;
    setDragEnabled(!readOnly);
    setAcceptDrops(!readOnly);
    setDragDropMode(readOnly ? QAbstractItemView::NoDragDrop : QAbstractItemView::InternalMove);
    setEditTriggers(readOnly ? QAbstractItemView::NoEditTriggers
                             : m_columns ? QAbstractItemView::DoubleClicked | QAbstractItemView::EditKeyPressed
                                         : QAbstractItemView::NoEditTriggers);
}

void DeviceTreeView::setSingleCheck(bool single)
{
    m_single = single;
    setItemDelegateForColumn(NameColumn, single ? new RadioCheckDelegate(this) : nullptr);
}

QString DeviceTreeView::singleCheckedIid() const
{
    if (m_singleIid.isEmpty())
        return {};
    const QStandardItem *item = hostItem(m_singleIid);
    return item && item->checkState() == Qt::Checked ? m_singleIid : QString();
}

void DeviceTreeView::contextMenuEvent(QContextMenuEvent *event)
{
    if (m_readOnly) {
        event->ignore();
        return;
    }
    QStandardItem *item = m_model->itemFromIndex(indexAt(event->pos()));
    if (item && (isSection(item) || isRemoteItem(item))) {
        nodeContextMenu(item, event->globalPos());
        return;
    }
    const QList<QStandardItem *> selected = selectedTopItems();
    QMenu menu(this);
    menu.setToolTipsVisible(true);
    QAction *addDevice = menu.addAction(icons::icon(QStringLiteral("menu_add_device")), QStringLiteral("Добавить устройство"));
    QAction *addRange = menu.addAction(icons::icon(QStringLiteral("menu_add_ip_range")), QStringLiteral("Добавить диапазон IP"));
    QAction *addFolder = menu.addAction(icons::icon(QStringLiteral("menu_folder")), QStringLiteral("Добавить папку"));
    menu.addSeparator();
    QAction *sort = menu.addAction(icons::icon(QStringLiteral("menu_sort")), QStringLiteral("Сортировать"));
    menu.addSeparator();
    QAction *rename = nullptr;
    if (isFolder(item))
        rename = menu.addAction(icons::icon(QStringLiteral("menu_folder")), QStringLiteral("Переименовать папку"));
    QAction *edit = nullptr;
    if (item && !isFolder(item) && selected.size() <= 1)
        edit = menu.addAction(icons::icon(QStringLiteral("menu_settings")), QStringLiteral("Редактировать"));
    QAction *remove = nullptr;
    if (!selected.isEmpty()) {
        remove = menu.addAction(icons::icon(QStringLiteral("menu_delete")),
                                selected.size() > 1 ? QStringLiteral("Удалить (%1)").arg(selected.size())
                                                    : QStringLiteral("Удалить"));
    }
    QAction *chosen = menu.exec(event->globalPos());
    if (!chosen)
        return;
    if (chosen == addDevice) {
        emit addDeviceRequested(pathOf(currentTargetGroup()));
    } else if (chosen == addRange) {
        emit addRangeRequested(pathOf(currentTargetGroup()));
    } else if (chosen == addFolder) {
        addFolderToCurrent();
    } else if (chosen == sort) {
        sortCurrentGroup();
    } else if (chosen == rename) {
        renameFolder(item);
    } else if (chosen == edit) {
        emit editHostRequested(item->data(IidRole).toString());
    } else if (chosen == remove) {
        deleteSelected();
    }
}


// --- Ноды ------------------------------------------------------------------------------------

void DeviceTreeView::rememberSections(bool withLocal)
{
    // Секции появляются свёрнутыми; раскрытые пользователем остаются раскрытыми после перестройки.
    QStandardItem *root = m_model->invisibleRootItem();
    for (int row = 0; row < root->rowCount(); ++row) {
        QStandardItem *child = root->child(row);
        if (!isSection(child) || (!withLocal && !isRemoteItem(child)))
            continue;
        const QString node = child->data(NodeRole).toString();
        if (isExpanded(child->index()))
            m_expandedSections.insert(node);
        else
            m_expandedSections.remove(node);
        if (!isRemoteItem(child))
            continue;
        // Папки, которых сейчас нет в дереве ноды, остаются запомненными: при переподключении
        // дерево ноды ненадолго бывает пустым.
        walkNodeFolders(child, [this](QStandardItem *folder, const QString &key) {
            if (isExpanded(folder->index()))
                m_expandedNodeFolders.insert(key);
            else
                m_expandedNodeFolders.remove(key);
        });
    }
}

void DeviceTreeView::walkNodeFolders(QStandardItem *parent,
                                     const std::function<void(QStandardItem *, const QString &)> &visit) const
{
    for (int row = 0; row < parent->rowCount(); ++row) {
        QStandardItem *folder = parent->child(row);
        if (!isFolder(folder))
            continue;
        const QStringList key = QStringList{folder->data(NodeRole).toString()} + pathOf(folder);
        visit(folder, key.join(QLatin1Char('/')));
        walkNodeFolders(folder, visit);
    }
}

QStandardItem *DeviceTreeView::localRoot() const
{
    return m_localSection ? m_localSection : m_model->invisibleRootItem();
}

bool DeviceTreeView::isRemoteItem(const QStandardItem *item) const
{
    if (!item)
        return false;
    const QString node = item->data(NodeRole).toString();
    return !node.isEmpty() && node != QLatin1String(LocalNode);
}

QStandardItem *DeviceTreeView::makeSection(const QString &nodeIid, const QString &name, bool online) const
{
    auto *item = new QStandardItem(icons::icon(online ? QStringLiteral("node_online") : QStringLiteral("node_offline")),
                                   name);
    item->setData(QLatin1String(NodeKind), KindRole);
    item->setData(nodeIid, NodeRole);
    item->setData(name, NodeNameRole);
    item->setCheckable(false);
    item->setEditable(false);
    // В секцию «Эта машина» можно перетаскивать локальные хосты, в секции нод - нельзя.
    Qt::ItemFlags flags = item->flags() & ~Qt::ItemIsDragEnabled;
    if (nodeIid == QLatin1String(LocalNode))
        flags |= Qt::ItemIsDropEnabled;
    else
        flags &= ~Qt::ItemIsDropEnabled;
    item->setFlags(flags);
    return item;
}

void DeviceTreeView::appendRemote(QStandardItem *parent, const QString &nodeIid, const QJsonArray &nodes,
                                  const QSet<QString> &checkedIids)
{
    // Дерево ноды в формате hosts.json: хост - объект с name и host, папка - {"Имя": [...]}.
    for (const QJsonValue &value : nodes) {
        const QJsonObject node = value.toObject();
        if (node.contains(QStringLiteral("host")) && node.contains(QStringLiteral("name"))) {
            QJsonObject host = node;
            const QString ref = nodeHostRef(nodeIid, node.value(QStringLiteral("iid")).toString());
            host.insert(QStringLiteral("iid"), ref);
            // Имя ноды - для строки «Нода» подсказки списка.
            host.insert(QStringLiteral("node_name"), parent->data(NodeNameRole).toString());
            QStandardItem *item = makeHost(host);
            item->setData(nodeIid, NodeRole);
            item->setFlags(item->flags() & ~(Qt::ItemIsDragEnabled | Qt::ItemIsDropEnabled));
            if (checkedIids.contains(ref))
                item->setCheckState(Qt::Checked);
            parent->appendRow(item);
            refreshHostIcon(item);
            continue;
        }
        for (auto it = node.constBegin(); it != node.constEnd(); ++it) {
            QStandardItem *folder = makeFolder(it.key());
            folder->setData(nodeIid, NodeRole);
            folder->setData(parent->data(NodeNameRole), NodeNameRole);
            folder->setFlags(folder->flags() & ~(Qt::ItemIsDragEnabled | Qt::ItemIsDropEnabled));
            parent->appendRow(folder);
            appendRemote(folder, nodeIid, it.value().toArray(), checkedIids);
            updateParentCheck(folder);
        }
    }
}

void DeviceTreeView::rebuildSections(const QSet<QString> &checkedIids)
{
    QStandardItem *root = m_model->invisibleRootItem();
    rememberSections(false);
    for (int row = root->rowCount() - 1; row >= 0; --row) {
        QStandardItem *child = root->child(row);
        if (isSection(child) && isRemoteItem(child))
            root->removeRow(row);
    }
    // Без секций сброс в корень разрешён, с секциями хосты кладутся только в «Эта машина».
    root->setFlags(m_showNodes ? root->flags() & ~Qt::ItemIsDropEnabled : root->flags() | Qt::ItemIsDropEnabled);
    if (!m_showNodes || m_columns)
        return;
    for (const NodeSection &section : m_sections) {
        QStandardItem *item = makeSection(section.iid, section.name, section.online);
        root->appendRow(item);
        appendRemote(item, section.iid, section.tree, checkedIids);
        if (m_expandedSections.contains(section.iid))
            setExpanded(item->index(), true);
        walkNodeFolders(item, [this](QStandardItem *folder, const QString &key) {
            if (m_expandedNodeFolders.contains(key))
                setExpanded(folder->index(), true);
        });
    }
}

bool DeviceTreeView::setNodeSections(const QList<NodeSection> &sections)
{
    // События нод приходят и без смены деревьев (связь, настройки): строки тогда не создаются
    // заново, меняется только значок доступности.
    const bool sameRows = std::equal(sections.cbegin(), sections.cend(), m_sections.cbegin(), m_sections.cend(),
                                     [](const NodeSection &a, const NodeSection &b) {
                                         return a.iid == b.iid && a.name == b.name && a.tree == b.tree;
                                     });
    if (sameRows) {
        QHash<QString, bool> changed;
        for (qsizetype i = 0; i < sections.size(); ++i) {
            if (sections.at(i).online != m_sections.at(i).online)
                changed.insert(sections.at(i).iid, sections.at(i).online);
        }
        m_sections = sections;
        const bool wasCascading = m_cascading;
        m_cascading = true;
        QStandardItem *root = m_model->invisibleRootItem();
        for (int row = 0; row < root->rowCount(); ++row) {
            QStandardItem *child = root->child(row);
            const auto online = changed.constFind(child->data(NodeRole).toString());
            if (isSection(child) && online != changed.constEnd())
                child->setIcon(icons::icon(*online ? QStringLiteral("node_online") : QStringLiteral("node_offline")));
        }
        m_cascading = wasCascading;
        return false;
    }
    QSet<QString> checked;
    for (const CheckedHost &host : checkedHosts())
        checked.insert(host.iid);
    const QSet<QString> before = checked;
    m_sections = sections;
    const bool wasCascading = m_cascading;
    m_cascading = true;
    rebuildSections(checked);
    m_cascading = wasCascading;
    QSet<QString> after;
    for (const CheckedHost &host : checkedHosts())
        after.insert(host.iid);
    if (after != before)
        emit checkedChanged();
    return true;
}

void DeviceTreeView::setShowNodes(bool show)
{
    if (show == m_showNodes || m_columns)
        return;
    QSet<QString> checked;
    for (const CheckedHost &host : checkedHosts())
        checked.insert(host.iid);
    const QStringList expanded = expandedPaths();
    QStandardItem *root = m_model->invisibleRootItem();
    m_cascading = true;
    m_showNodes = show;
    if (show) {
        // Локальные хосты переходят в секцию «Эта машина» со своими отметками.
        QList<QList<QStandardItem *>> rows;
        while (root->rowCount() > 0)
            rows.append(root->takeRow(0));
        m_localSection = makeSection(QLatin1String(LocalNode), LocalNodeName, true);
        root->appendRow(m_localSection);
        for (const auto &row : rows)
            m_localSection->appendRow(row);
        if (m_expandedSections.contains(QLatin1String(LocalNode)))
            setExpanded(m_localSection->index(), true);
    } else if (m_localSection) {
        rememberSections(true);
        QStandardItem *section = m_localSection;
        m_localSection = nullptr;
        rebuildSections(checked);  // секции нод убираются
        QList<QList<QStandardItem *>> rows;
        while (section->rowCount() > 0)
            rows.append(section->takeRow(0));
        root->removeRow(section->row());
        for (const auto &row : rows)
            root->appendRow(row);
    }
    rebuildSections(checked);
    m_cascading = false;
    setExpandedPaths(expanded);
    emit checkedChanged();
}

void DeviceTreeView::setSubtreeChecked(QStandardItem *parent, bool checked)
{
    m_cascading = true;
    std::function<void(QStandardItem *)> walk = [&](QStandardItem *item) {
        for (int row = 0; row < item->rowCount(); ++row) {
            QStandardItem *child = item->child(row);
            if (!isSection(child))
                child->setCheckState(checked ? Qt::Checked : Qt::Unchecked);
            if (!isContainer(child))
                refreshHostIcon(child);
            walk(child);
        }
    };
    walk(parent);
    for (QStandardItem *p = isFolder(parent) ? parent : nullptr; p; p = p->parent())
        updateParentCheck(p);
    m_cascading = false;
    emit checkedChanged();
}

void DeviceTreeView::nodeContextMenu(QStandardItem *item, const QPoint &globalPos)
{
    const QString node = item->data(NodeRole).toString();
    const bool local = node == QLatin1String(LocalNode);
    bool online = local;
    for (const NodeSection &section : m_sections) {
        if (section.iid == node)
            online = section.online;
    }
    QMenu menu(this);
    if (isSection(item)) {
        // На недоступной ноде операции через неё («Обновить») не работают.
        QAction *add = local ? menu.addAction(icons::icon(QStringLiteral("menu_add_device")),
                                              QStringLiteral("Добавить устройство"))
                             : nullptr;
        QAction *refresh = local || online ? menu.addAction(icons::icon(QStringLiteral("menu_refresh")),
                                                            QStringLiteral("Обновить список хостов"))
                                           : nullptr;
        QAction *checkAll = menu.addAction(icons::icon(QStringLiteral("menu_check_all")), QStringLiteral("Отметить все хосты"));
        QAction *uncheckAll = menu.addAction(icons::icon(QStringLiteral("menu_uncheck_all")),
                                             QStringLiteral("Снять отметку со всех хостов"));
        menu.addSeparator();
        QAction *hide = nullptr;
        QAction *remove = nullptr;
        if (!local) {
            hide = menu.addAction(icons::icon(QStringLiteral("menu_hide")), QStringLiteral("Скрыть ноду"));
            remove = menu.addAction(icons::icon(QStringLiteral("menu_delete")), QStringLiteral("Удалить ноду из настроек…"));
        }
        QAction *chosen = menu.exec(globalPos);
        if (!chosen)
            return;
        if (chosen == add)
            emit addDeviceRequested({});
        else if (chosen == refresh)
            emit nodeRefreshRequested(node);
        else if (chosen == checkAll || chosen == uncheckAll)
            setSubtreeChecked(item, chosen == checkAll);
        else if (chosen == hide)
            emit nodeHideRequested(node);
        else if (chosen == remove)
            emit nodeRemoveRequested(node);
        return;
    }
    if (isFolder(item)) {
        // Папка ноды: только отметки её хостов.
        if (!item->hasChildren())
            return;
        QAction *checkAll = menu.addAction(icons::icon(QStringLiteral("menu_check_all")), QStringLiteral("Отметить все хосты"));
        QAction *uncheckAll = menu.addAction(icons::icon(QStringLiteral("menu_uncheck_all")),
                                             QStringLiteral("Снять отметку со всех хостов"));
        QAction *chosen = menu.exec(globalPos);
        if (chosen == checkAll || chosen == uncheckAll)
            setSubtreeChecked(item, chosen == checkAll);
        return;
    }
    if (!online) {
        menu.addAction(QStringLiteral("Нода недоступна"))->setEnabled(false);
        menu.exec(globalPos);
        return;
    }
    QAction *edit = menu.addAction(icons::icon(QStringLiteral("menu_settings")), QStringLiteral("Редактировать"));
    menu.addSeparator();
    QAction *remove = menu.addAction(icons::icon(QStringLiteral("menu_delete")), QStringLiteral("Удалить"));
    QAction *chosen = menu.exec(globalPos);
    if (chosen == edit)
        emit nodeHostEditRequested(node, hostJson(item));
    else if (chosen == remove)
        emit nodeHostDeleteRequested(node, hostJson(item));
}

} // namespace dno
