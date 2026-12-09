#include "ui/tools/snapshots.h"
#include "core/coreconnection.h"
#include "protocol/configfile.h"
#include "ui/common/combodelegate.h"
#include "ui/common/icons.h"
#include "ui/common/progressdelegate.h"
#include "ui/common/viewstate.h"
#include "ui/main/devicetree.h"

#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QCloseEvent>
#include <QPainter>
#include <QComboBox>
#include <QDateTime>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QMenu>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QRadioButton>
#include <QSettings>
#include <QSplitter>
#include <QStandardItemModel>
#include <QStandardPaths>
#include <QStyledItemDelegate>
#include <QTimer>
#include <QTreeWidget>
#include <QUrl>
#include <QUuid>
#include <QVBoxLayout>

#include <algorithm>
#include <functional>

namespace dno {

namespace {

const QStringList Terminal{QStringLiteral("done"), QStringLiteral("failed"), QStringLiteral("cancelled"),
                           QStringLiteral("rebooting"), QStringLiteral("lost")};

QString str(const QJsonObject &object, const char *key)
{
    return object.value(QLatin1String(key)).toString();
}

QString sizeText(double bytes)
{
    if (bytes < 0)
        return {};
    return QLocale().formattedDataSize(qint64(bytes), 1, QLocale::DataSizeTraditionalFormat);
}

QString targetPath(const QString &target)
{
    return target == QLatin1String("home") ? QStringLiteral("/home") : QStringLiteral("/");
}

QString dateText(double seconds)
{
    return QDateTime::fromSecsSinceEpoch(qint64(seconds)).toString(QStringLiteral("dd.MM.yyyy HH:mm"));
}

} // namespace

SnapshotsDialog::SnapshotsDialog(CoreConnection *connection, const QJsonArray &tree, QWidget *parent)
    : QDialog(parent), m_connection(connection)
{
    setSizeGripEnabled(true);
    setWindowTitle(QStringLiteral("Снимки ФС"));
    setMinimumSize(720, 480);
    resize(1180, 760);
    buildUi();
    m_tree->loadSnapshot(tree);
    buildColumns();
    connect(m_tree, &DeviceTreeView::checkedChanged, this, &SnapshotsDialog::updateButtons);
    m_settings = new QSettings(ViewState::fileName(), configfile::settingsFormat(), this);
    m_settings->beginGroup(QStringLiteral("snapshots"));
    restoreState();
    updateButtons();
}

void SnapshotsDialog::buildUi()
{
    auto *layout = new QVBoxLayout(this);
    // Одна строка над деревом: поиск снимков, меню действий, поиск хоста, ход и «Прервать».
    auto *bar = new QHBoxLayout;
    // Иконки темы: ключ в свойстве dnoIconKey, MainWindow::refreshIcons перерисует их при смене темы.
    auto themed = [](auto *target, const char *key) {
        target->setIcon(icons::icon(QLatin1String(key)));
        target->setProperty("dnoIconKey", QLatin1String(key));
    };
    m_scanButton = new QPushButton(QStringLiteral("Найти снимки"));
    themed(m_scanButton, "snapshot_find");
    m_scanButton->setToolTip(QStringLiteral("Показать снимки / и /home на отмеченных хостах"));

    auto *snapshotsMenu = new QMenu(this);
    snapshotsMenu->setToolTipsVisible(true);
    m_createAction = snapshotsMenu->addAction(QStringLiteral("Создать снимок…"));
    m_restoreAction = snapshotsMenu->addAction(QStringLiteral("Восстановить выбранные…"));
    m_deleteAction = snapshotsMenu->addAction(QStringLiteral("Удалить выбранные…"));
    themed(m_createAction, "snapshot_create");
    themed(m_restoreAction, "snapshot_restore");
    themed(m_deleteAction, "menu_delete");
    snapshotsMenu->addSeparator();
    m_rebootAction = snapshotsMenu->addAction(QStringLiteral("Перезагрузить после восстановления"));
    // Флажки меню без иконок: у отмеченного пункта с иконкой стиль рисует иконку вместо галочки.
    m_rebootAction->setCheckable(true);
    m_rebootAction->setChecked(true);
    m_rebootAction->setToolTip(QStringLiteral("Восстановление действует после перезагрузки хоста"));
    m_logoutAction = snapshotsMenu->addAction(QStringLiteral("Завершить сеансы пользователей перед восстановлением /home"));
    m_logoutAction->setCheckable(true);
    m_logoutAction->setChecked(true);
    m_logoutAction->setToolTip(QStringLiteral("Пользователи за компьютером выходят из системы до копирования /home: "
                                              "открытые программы иначе пишут в файлы во время восстановления, "
                                              "а при выходе перезаписывают восстановленные настройки. "
                                              "Сеансы SSH не завершаются"));
    m_snapshotsButton = new QPushButton(QStringLiteral("Снимки"));
    m_snapshotsButton->setMenu(snapshotsMenu);
    themed(m_snapshotsButton, "snapshot");

    auto *profilesMenu = new QMenu(this);
    profilesMenu->setToolTipsVisible(true);
    m_backupAction = profilesMenu->addAction(QStringLiteral("Сохранить на этот компьютер…"));
    m_deployAction = profilesMenu->addAction(QStringLiteral("Развернуть на хостах…"));
    themed(m_backupAction, "menu_download");
    themed(m_deployAction, "menu_upload");
    m_profilesButton = new QPushButton(QStringLiteral("Папки пользователей"));
    m_profilesButton->setMenu(profilesMenu);
    themed(m_profilesButton, "user_folders");

    m_search = new QLineEdit;
    m_search->setPlaceholderText(QStringLiteral("Поиск хоста"));
    m_search->setClearButtonEnabled(true);
    m_progress = new QProgressBar;
    m_progress->setRange(0, 1);
    m_progress->setValue(0);
    m_progress->setTextVisible(true);
    m_progress->setFormat(QString());
    m_progress->setFixedWidth(220);
    m_abortButton = new QPushButton(QStringLiteral("Прервать"));
    themed(m_abortButton, "menu_abort");
    m_abortButton->setEnabled(false);
    bar->addWidget(m_scanButton);
    bar->addWidget(m_snapshotsButton);
    bar->addWidget(m_profilesButton);
    bar->addWidget(m_search, 1);
    bar->addWidget(m_progress);
    bar->addWidget(m_abortButton);
    layout->addLayout(bar);
    connect(m_scanButton, &QPushButton::clicked, this, [this] { runAction(QStringLiteral("scan")); });
    connect(m_createAction, &QAction::triggered, this, &SnapshotsDialog::createClicked);
    connect(m_restoreAction, &QAction::triggered, this, &SnapshotsDialog::restoreClicked);
    connect(m_deleteAction, &QAction::triggered, this, &SnapshotsDialog::deleteClicked);
    connect(m_backupAction, &QAction::triggered, this, &SnapshotsDialog::backupClicked);
    connect(m_deployAction, &QAction::triggered, this, &SnapshotsDialog::deployClicked);
    connect(m_abortButton, &QPushButton::clicked, this, &SnapshotsDialog::abortRun);

    m_splitter = new QSplitter(Qt::Vertical);
    m_tree = new DeviceTreeView;
    m_tree->setReadOnly(true);
    m_tree->setHeaderHidden(false);
    m_tree->setContextMenuPolicy(Qt::CustomContextMenu);
    m_tree->setSelectionMode(QAbstractItemView::ExtendedSelection);
    connect(m_search, &QLineEdit::textChanged, m_tree, &DeviceTreeView::applyFilter);
    m_splitter->addWidget(m_tree);
    m_log = new QPlainTextEdit;
    m_log->setReadOnly(true);
    m_log->setPlaceholderText(QStringLiteral("Журнал"));
    m_splitter->addWidget(m_log);
    m_splitter->setStretchFactor(0, 4);
    m_splitter->setStretchFactor(1, 1);
    layout->addWidget(m_splitter, 1);

    auto *bottom = new QHBoxLayout;
    m_status = new QLabel(QStringLiteral("Отметьте хосты и нажмите «Найти снимки»"));
    bottom->addWidget(m_status, 1);
    auto *buttons = new QDialogButtonBox;
    QPushButton *close = buttons->addButton(QStringLiteral("Закрыть"), QDialogButtonBox::RejectRole);
    connect(close, &QPushButton::clicked, this, &SnapshotsDialog::reject);
    m_buttonBox = buttons;
    bottom->addWidget(buttons);
    layout->addLayout(bottom);

    auto provider = [this](const QModelIndex &index) {
        const QString iid = index.siblingAtColumn(HostColumn).data(DeviceTreeView::IidRole).toString();
        return index.column() == UsersColumn ? userChoicesFor(iid) : choicesFor(iid, targetOfColumn(index.column()));
    };
    auto *choice = new ComboBoxDelegate(ChoiceRole, [provider](const QModelIndex &index) {
        QList<ComboBoxDelegate::Choice> choices;
        for (const auto &item : provider(index))
            choices.append({item.first, item.second});
        return choices;
    }, m_tree);
    m_tree->setItemDelegateForColumn(RootColumn, choice);
    m_tree->setItemDelegateForColumn(HomeColumn, choice);
    m_tree->setItemDelegateForColumn(UsersColumn, choice);
    m_tree->setItemDelegateForColumn(ProgressColumn, new ProgressDelegate(ProgressRole, m_tree));
    // Список открывается одним щелчком (правка ячеек дерева иначе выключена).
    choice->openOnClick(m_tree, [this] { return !m_running; });
    connect(m_tree, &QWidget::customContextMenuRequested, this, &SnapshotsDialog::showCellMenu);
    connect(m_tree->treeModel(), &QStandardItemModel::itemChanged, this, [this](QStandardItem *item) {
        if (m_syncing || (item->column() != RootColumn && item->column() != HomeColumn && item->column() != UsersColumn))
            return;
        const QString iid = iidOf(item);
        if (iid.isEmpty())
            return;
        if (item->column() == UsersColumn)
            setUserChoice(iid, item->data(ChoiceRole).toString());
        else
            setChoice(iid, targetOfColumn(item->column()), item->data(ChoiceRole).toString());
    });
}

void SnapshotsDialog::buildColumns()
{
    // Колонки строк хостов; дерево перечитано - ячейки создаются заново.
    m_syncing = true;
    QStandardItemModel *model = m_tree->treeModel();
    model->setColumnCount(ColumnCount);
    const QStringList headers{QStringLiteral("Хосты"), QStringLiteral("ФС"), QStringLiteral("Снимок /"),
                              QStringLiteral("Снимок /home"), QStringLiteral("Пользователи"), QStringLiteral("Ход"),
                              QStringLiteral("Состояние")};
    for (int column = 0; column < ColumnCount; ++column)
        model->setHorizontalHeaderItem(column, new QStandardItem(headers.at(column)));
    QStringList iids;
    std::function<void(QStandardItem *)> walk = [&](QStandardItem *parent) {
        for (int row = 0; row < parent->rowCount(); ++row) {
            QStandardItem *child = parent->child(row, HostColumn);
            if (!child)
                continue;
            for (int column = 1; column < ColumnCount; ++column) {
                if (parent->child(row, column))
                    continue;
                auto *cell = new QStandardItem;
                cell->setEditable(false);
                parent->setChild(row, column, cell);
            }
            const QString iid = child->data(DeviceTreeView::IidRole).toString();
            if (!iid.isEmpty() && child->rowCount() == 0 && !child->hasChildren()) {
                m_names.insert(iid, child->text());
                iids.append(iid);
            }
            walk(child);
        }
    };
    walk(model->invisibleRootItem());
    m_syncing = false;
    for (const QString &iid : std::as_const(iids))
        updateRow(iid);
}

QString SnapshotsDialog::targetOfColumn(int column)
{
    return column == HomeColumn ? QStringLiteral("home") : QStringLiteral("root");
}

QString SnapshotsDialog::iidOf(const QStandardItem *item) const
{
    QStandardItemModel *model = m_tree->treeModel();
    const QModelIndex index = model->indexFromItem(item).siblingAtColumn(HostColumn);
    return index.data(DeviceTreeView::IidRole).toString();
}

QString SnapshotsDialog::hostName(const QString &iid) const
{
    return m_names.value(iid, iid);
}

QStandardItem *SnapshotsDialog::cell(const QString &iid, int column) const
{
    QStandardItem *host = m_tree->hostItem(iid);
    if (!host)
        return nullptr;
    if (column == HostColumn)
        return host;
    QStandardItem *parent = host->parent() ? host->parent() : m_tree->treeModel()->invisibleRootItem();
    return parent->child(host->row(), column);
}

QString SnapshotsDialog::snapshotLabel(const SnapshotEntry &entry)
{
    QString text = entry.created > 0
                       ? QDateTime::fromSecsSinceEpoch(qint64(entry.created)).toString(QStringLiteral("dd.MM.yyyy HH:mm"))
                       : entry.id;
    if (!entry.name.isEmpty())
        text += QStringLiteral(" · ") + entry.name;
    if (entry.kind == QLatin1String("pre-restore") && entry.name.isEmpty())
        text += QStringLiteral(" · до восстановления");
    return text;
}

QList<QPair<QString, QString>> SnapshotsDialog::choicesFor(const QString &iid, const QString &target) const
{
    QList<QPair<QString, QString>> choices{{QString(), QStringLiteral("- не выбран -")}};
    const auto host = m_hosts.constFind(iid);
    if (host == m_hosts.cend())
        return choices;
    for (const SnapshotEntry &entry : host->targets.value(target).snapshots)
        choices.append({entry.id, snapshotLabel(entry)});
    return choices;
}

QList<QPair<QString, QString>> SnapshotsDialog::userChoicesFor(const QString &iid) const
{
    const QList<QPair<QString, bool>> users = m_hosts.value(iid).users;
    QList<QPair<QString, QString>> choices{{QStringLiteral("*"), QStringLiteral("Все пользователи (%1)").arg(users.size())}};
    for (const auto &user : users)
        choices.append({user.first, user.second ? QStringLiteral("%1 (в системе)").arg(user.first) : user.first});
    return choices;
}

void SnapshotsDialog::setUserChoice(const QString &iid, const QString &user)
{
    if (user.isEmpty() || user == QLatin1String("*"))
        m_userChoices.remove(iid);
    else
        m_userChoices.insert(iid, user);
    updateRow(iid);
    updateButtons();
}

QStringList SnapshotsDialog::snapshotIds(const QString &iid, const QString &target) const
{
    QStringList ids;
    for (const SnapshotEntry &entry : m_hosts.value(iid).targets.value(target).snapshots)
        ids.append(entry.id);
    return ids;
}

QString SnapshotsDialog::choice(const QString &iid, const QString &target) const
{
    return m_choices.value(iid).value(target);
}

void SnapshotsDialog::setChoice(const QString &iid, const QString &target, const QString &id)
{
    if (id.isEmpty() || !snapshotIds(iid, target).contains(id))
        m_choices[iid].remove(target);
    else
        m_choices[iid].insert(target, id);
    updateRow(iid);
    updateButtons();
}

int SnapshotsDialog::chooseSameEverywhere(const QString &iid, const QString &target)
{
    const QString chosen = choice(iid, target);
    QString name;
    for (const SnapshotEntry &entry : m_hosts.value(iid).targets.value(target).snapshots) {
        if (entry.id == chosen)
            name = entry.name;
    }
    if (chosen.isEmpty() || name.isEmpty())
        return 0;
    int count = 0;
    for (const QString &other : checkedIids()) {
        // Снимки списка - новые первыми: берётся самый новый с тем же именем.
        for (const SnapshotEntry &entry : m_hosts.value(other).targets.value(target).snapshots) {
            if (entry.name == name && entry.kind != QLatin1String("pre-restore")) {
                m_choices[other].insert(target, entry.id);
                updateRow(other);
                ++count;
                break;
            }
        }
    }
    updateButtons();
    return count;
}

void SnapshotsDialog::showCellMenu(const QPoint &pos)
{
    const QModelIndex index = m_tree->indexAt(pos);
    const QString iid = index.siblingAtColumn(HostColumn).data(DeviceTreeView::IidRole).toString();
    if (iid.isEmpty() || m_running)
        return;
    const QString target = index.column() == HomeColumn ? QStringLiteral("home") : QStringLiteral("root");
    QMenu menu(this);
    QString name;
    for (const SnapshotEntry &entry : m_hosts.value(iid).targets.value(target).snapshots) {
        if (entry.id == choice(iid, target))
            name = entry.name;
    }
    QAction *same = menu.addAction(name.isEmpty() ? QStringLiteral("Выбрать такой же снимок у отмеченных хостов")
                                                  : QStringLiteral("Выбрать «%1» (%2) у отмеченных хостов").arg(name, targetPath(target)));
    same->setEnabled(!name.isEmpty());
    connect(same, &QAction::triggered, this, [this, iid, target] {
        const int count = chooseSameEverywhere(iid, target);
        m_status->setText(QStringLiteral("Снимок выбран у %1 хостов").arg(count));
    });
    QAction *latest = menu.addAction(QStringLiteral("Выбрать последний снимок %1 у отмеченных хостов").arg(targetPath(target)));
    connect(latest, &QAction::triggered, this, [this, target] {
        for (const QString &other : checkedIids()) {
            for (const SnapshotEntry &entry : m_hosts.value(other).targets.value(target).snapshots) {
                if (entry.kind != QLatin1String("pre-restore")) {
                    m_choices[other].insert(target, entry.id);
                    break;
                }
            }
            updateRow(other);
        }
        updateButtons();
    });
    QAction *clear = menu.addAction(QStringLiteral("Снять выбор снимков у всех хостов"));
    connect(clear, &QAction::triggered, this, [this] {
        const QStringList iids = m_choices.keys();
        m_choices.clear();
        for (const QString &other : iids)
            updateRow(other);
        updateButtons();
    });
    menu.exec(m_tree->viewport()->mapToGlobal(pos));
}

// --- Строки -------------------------------------------------------------------------------

void SnapshotsDialog::updateRow(const QString &iid)
{
    QStandardItem *fs = cell(iid, FsColumn);
    if (!fs)
        return;
    const SnapshotHost host = m_hosts.value(iid);
    m_syncing = true;
    // ФС: файловые системы корня и /home, подробности - в подсказке.
    QStringList kinds;
    QStringList details;
    for (const QString &target : {QStringLiteral("root"), QStringLiteral("home")}) {
        const auto it = host.targets.constFind(target);
        if (it == host.targets.cend())
            continue;
        if (!it->fstype.isEmpty() && !kinds.contains(it->fstype))
            kinds.append(it->fstype);
        QString line = QStringLiteral("%1: %2").arg(it->path, it->fstype.isEmpty() ? QStringLiteral("?") : it->fstype);
        if (it->free >= 0)
            line += QStringLiteral(", свободно %1").arg(sizeText(it->free));
        if (!it->method.isEmpty())
            line += QStringLiteral("\nспособ: ") + it->method;
        if (!it->store.isEmpty())
            line += QStringLiteral("\nснимки: ") + it->store;
        if (!it->supported)
            line += QStringLiteral("\nне поддерживается: ") + it->reason;
        for (const QString &warning : it->warnings)
            line += QStringLiteral("\n") + warning;
        details.append(line);
    }
    fs->setText(kinds.join(QStringLiteral(", ")));
    fs->setToolTip(details.join(QStringLiteral("\n")));
    for (int column : {RootColumn, HomeColumn}) {
        QStandardItem *item = cell(iid, column);
        if (!item)
            continue;
        const QString target = targetOfColumn(column);
        const SnapshotTarget info = host.targets.value(target);
        const QString chosen = choice(iid, target);
        QString text;
        QString tip;
        bool editable = false;
        if (!host.scanned) {
            text = QString();
        } else if (!host.targets.contains(target)) {
            text = QStringLiteral("нет данных");
        } else if (!info.supported) {
            text = QStringLiteral("не поддерживается");
            tip = info.reason;
        } else if (info.snapshots.isEmpty()) {
            text = QStringLiteral("нет снимков");
        } else {
            editable = true;
            text = QStringLiteral("- не выбран - (%1)").arg(info.snapshots.size());
            for (const SnapshotEntry &entry : info.snapshots) {
                if (entry.id == chosen) {
                    text = snapshotLabel(entry);
                    tip = entry.comment.isEmpty() ? entry.id : entry.id + QStringLiteral("\n") + entry.comment;
                    if (entry.mounted)
                        tip += QStringLiteral("\nсейчас смонтирован (ждёт перезагрузки)");
                }
            }
            if (tip.isEmpty())
                tip = QStringLiteral("Щёлкните, чтобы выбрать снимок");
        }
        if (info.pendingReboot)
            tip += (tip.isEmpty() ? QString() : QStringLiteral("\n")) + QStringLiteral("Восстановление ждёт перезагрузки");
        item->setText(text);
        item->setToolTip(tip);
        item->setData(chosen, ChoiceRole);
        item->setEditable(editable);
        item->setData(chosen.isEmpty() && editable ? QVariant(m_tree->palette().color(QPalette::PlaceholderText))
                                                    : QVariant(),
                      Qt::ForegroundRole);
    }
    if (QStandardItem *item = cell(iid, UsersColumn)) {
        const QString chosen = userChoice(iid);
        QString text;
        QStringList tip;
        bool editable = false;
        if (host.scanned && host.users.isEmpty()) {
            text = QStringLiteral("нет пользователей");
        } else if (host.scanned) {
            editable = true;
            for (const auto &choice : userChoicesFor(iid)) {
                if (choice.first == chosen)
                    text = choice.second;
            }
            for (const auto &user : host.users)
                tip.append(user.second ? QStringLiteral("%1 - в системе").arg(user.first) : user.first);
            tip.append(QStringLiteral("Щёлкните, чтобы выбрать, чью папку сохранить"));
        }
        item->setText(text);
        item->setToolTip(tip.join(QStringLiteral("\n")));
        item->setData(chosen, ChoiceRole);
        item->setEditable(editable);
    }
    // Ход: полоса с процентом; без процента - только этап. При 100% у идущей операции
    // (перезагрузка хоста после восстановления) на полосе - этап.
    if (QStandardItem *item = cell(iid, ProgressColumn)) {
        const bool active = !host.state.isEmpty() && !Terminal.contains(host.state);
        if (host.percent >= 0 && (active || host.state == QLatin1String("done") || host.state == QLatin1String("rebooting"))) {
            item->setData(QPoint(int(host.percent), 100), ProgressRole);
            item->setText(active && host.percent >= 100 && !host.phase.isEmpty() ? host.phase
                                                                                 : QStringLiteral("%1%").arg(int(host.percent)));
        } else {
            item->setData(QVariant(), ProgressRole);
            item->setText(active ? host.phase : QString());
        }
    }
    if (QStandardItem *item = cell(iid, StateColumn)) {
        QString icon;
        QString text = host.phase;
        if (host.state == QLatin1String("queued")) {
            icon = QStringLiteral("result_pending");
        } else if (host.state == QLatin1String("connecting") || host.state == QLatin1String("running")) {
            icon = QStringLiteral("result_executing");
        } else if (host.state == QLatin1String("done")) {
            icon = host.warnings.isEmpty() ? QStringLiteral("result_success") : QStringLiteral("result_warning");
        } else if (host.state == QLatin1String("rebooting")) {
            icon = QStringLiteral("result_success");
            text = QStringLiteral("Восстановлено, перезагрузка");
        } else if (host.state == QLatin1String("failed")) {
            icon = QStringLiteral("result_failure");
            text = host.error.isEmpty() ? QStringLiteral("Ошибка") : host.error;
        } else if (host.state == QLatin1String("cancelled")) {
            icon = QStringLiteral("result_cancelled");
            text = QStringLiteral("Отменено");
        } else if (host.state == QLatin1String("lost")) {
            icon = QStringLiteral("result_warning");
            text = host.error;
        }
        QStringList tip;
        if (!host.error.isEmpty())
            tip.append(host.error);
        tip += host.warnings;
        item->setText(text);
        item->setIcon(icon.isEmpty() ? QIcon() : icons::icon(icon));
        item->setToolTip(tip.join(QStringLiteral("\n")));
    }
    m_syncing = false;
}

void SnapshotsDialog::updateProgress()
{
    if (m_runHosts.isEmpty())
        return;
    int sum = 0;
    int finished = 0;
    for (const QString &iid : std::as_const(m_runHosts)) {
        const SnapshotHost host = m_hosts.value(iid);
        if (Terminal.contains(host.state)) {
            sum += 100;
            ++finished;
        } else if (host.percent >= 0) {
            sum += int(host.percent);
        }
    }
    m_progress->setRange(0, int(m_runHosts.size()) * 100);
    m_progress->setValue(sum);
    m_progress->setFormat(QStringLiteral("%1 из %2").arg(finished).arg(m_runHosts.size()));
}

// --- Запуск -------------------------------------------------------------------------------

QStringList SnapshotsDialog::checkedIids() const
{
    QStringList iids;
    for (const CheckedHost &host : m_tree->checkedHosts()) {
        if (!host.iid.isEmpty() && nodeOfRef(host.iid).isEmpty())
            iids.append(host.iid);
    }
    return iids;
}

QJsonArray SnapshotsDialog::choiceItems() const
{
    QJsonArray items;
    for (const QString &iid : checkedIids()) {
        const QHash<QString, QString> chosen = m_choices.value(iid);
        if (chosen.isEmpty())
            continue;
        QJsonObject item{{QStringLiteral("iid"), iid}};
        for (auto it = chosen.cbegin(); it != chosen.cend(); ++it)
            item.insert(it.key(), it.value());
        items.append(item);
    }
    return items;
}

void SnapshotsDialog::updateButtons()
{
    bool checked = !checkedIids().isEmpty();
    bool chosen = !choiceItems().isEmpty();
    // Неактивный пункт меню объясняет в подсказке, чего не хватает.
    const QString needHosts = checked ? QString() : QStringLiteral("Отметьте хосты в дереве");
    const QString needChoice = chosen ? QString()
                                      : QStringLiteral("Выберите снимок в строках отмеченных хостов (после «Найти снимки»)");
    // Во время операции пункты неактивны, как и кнопки-меню.
    checked = checked && !m_running;
    chosen = chosen && !m_running;
    m_scanButton->setEnabled(checked);
    m_snapshotsButton->setEnabled(!m_running);
    m_profilesButton->setEnabled(!m_running);
    m_createAction->setEnabled(checked);
    m_createAction->setToolTip(checked ? QStringLiteral("Создать снимок / или /home на отмеченных хостах") : needHosts);
    m_restoreAction->setEnabled(chosen);
    m_restoreAction->setToolTip(chosen ? QStringLiteral("Восстановить снимки, выбранные в строках отмеченных хостов")
                                       : needChoice);
    m_deleteAction->setEnabled(chosen);
    m_deleteAction->setToolTip(chosen ? QStringLiteral("Удалить снимки, выбранные в строках отмеченных хостов") : needChoice);
    m_backupAction->setEnabled(checked);
    m_backupAction->setToolTip(checked ? QStringLiteral("Архив домашних папок пользователей, выбранных в столбце "
                                                        "«Пользователи», в каталог на этом компьютере")
                                       : needHosts);
    m_deployAction->setEnabled(checked);
    m_deployAction->setToolTip(checked ? QStringLiteral("Развернуть сохранённую папку пользователю отмеченных хостов "
                                                        "или в /etc/skel")
                                       : needHosts);
}

void SnapshotsDialog::setRunning(bool running)
{
    m_running = running;
    m_abortButton->setEnabled(running);
    updateButtons();
}

bool SnapshotsDialog::runAction(const QString &action, const QJsonObject &options)
{
    if (m_running)
        return false;
    QJsonArray items;
    if (action == QLatin1String("scan") || action == QLatin1String("create") || action == QLatin1String("deploy") ||
        action == QLatin1String("skel")) {
        for (const QString &iid : checkedIids())
            items.append(QJsonObject{{QStringLiteral("iid"), iid}});
    } else if (action == QLatin1String("backup")) {
        for (const QString &iid : checkedIids())
            items.append(QJsonObject{{QStringLiteral("iid"), iid},
                                     {QStringLiteral("users"), QJsonArray{userChoice(iid)}}});
    } else {
        items = choiceItems();
    }
    if (items.isEmpty())
        return false;
    m_runHosts.clear();
    for (const QJsonValue &value : std::as_const(items)) {
        const QString iid = value.toObject().value(QStringLiteral("iid")).toString();
        m_runHosts.append(iid);
        SnapshotHost &host = m_hosts[iid];
        host.state = QStringLiteral("queued");
        host.phase = QStringLiteral("В очереди");
        host.error.clear();
        host.warnings.clear();
        host.percent = -1;
        updateRow(iid);
    }
    static const QHash<QString, QString> titles{
        {QStringLiteral("scan"), QStringLiteral("Поиск снимков")},
        {QStringLiteral("create"), QStringLiteral("Создание снимков")},
        {QStringLiteral("delete"), QStringLiteral("Удаление снимков")},
        {QStringLiteral("restore"), QStringLiteral("Восстановление снимков")},
        {QStringLiteral("backup"), QStringLiteral("Сохранение папок пользователей")},
        {QStringLiteral("deploy"), QStringLiteral("Развёртывание папки пользователя")},
        {QStringLiteral("skel"), QStringLiteral("Развёртывание в /etc/skel")}};
    m_runAction = action;
    m_runId = QUuid::createUuid().toString(QUuid::Id128);
    m_log->appendPlainText(QStringLiteral("--- %1: %2 хостов").arg(titles.value(action, action)).arg(items.size()));
    m_status->setText(titles.value(action, action) + QStringLiteral("…"));
    setRunning(true);
    updateProgress();
    const QString runId = m_runId;
    m_connection->request("POST", QStringLiteral("/snapshots/runs"),
                          QJsonObject{{QStringLiteral("run_id"), runId},
                                      {QStringLiteral("action"), action},
                                      {QStringLiteral("items"), items},
                                      {QStringLiteral("options"), options}},
                          {}, this, [this, runId](const ApiResult &result) {
                              if (result.ok || runId != m_runId || !m_running)
                                  return;
                              m_log->appendPlainText(QStringLiteral("Ошибка запуска: %1").arg(result.message));
                              for (const QString &iid : std::as_const(m_runHosts)) {
                                  m_hosts[iid].state.clear();
                                  m_hosts[iid].phase.clear();
                                  updateRow(iid);
                              }
                              m_status->setText(QStringLiteral("Ошибка запуска: %1").arg(result.message));
                              m_runId.clear();
                              setRunning(false);
                          });
    return true;
}

void SnapshotsDialog::abortRun()
{
    if (!m_running || m_runId.isEmpty())
        return;
    m_abortButton->setEnabled(false);
    m_status->setText(m_runAction == QLatin1String("restore")
                          ? QStringLiteral("Прерывание: восстановление, которое уже меняет систему, будет доведено до конца")
                          : QStringLiteral("Прерывание…"));
    m_connection->request("POST", QStringLiteral("/snapshots/runs/%1/cancel").arg(m_runId), QJsonValue(), {},
                          m_connection, [](const ApiResult &) {});
}

void SnapshotsDialog::createClicked()
{
    QDialog dialog(this);
    dialog.setWindowTitle(QStringLiteral("Создать снимок"));
    auto *form = new QFormLayout(&dialog);
    auto *name = new QLineEdit;
    name->setMaxLength(100);
    name->setPlaceholderText(QStringLiteral("например, Перед уроком"));
    auto *comment = new QLineEdit;
    comment->setMaxLength(500);
    auto *root = new QCheckBox(QStringLiteral("/ (система и программы)"));
    auto *home = new QCheckBox(QStringLiteral("/home (файлы пользователей)"));
    root->setChecked(m_createTargets.contains(QStringLiteral("root")));
    home->setChecked(m_createTargets.contains(QStringLiteral("home")));
    form->addRow(QStringLiteral("Имя:"), name);
    form->addRow(QStringLiteral("Комментарий:"), comment);
    form->addRow(QStringLiteral("Тома:"), root);
    form->addRow(QString(), home);
    auto *hint = new QLabel(QStringLiteral("btrfs - мгновенный снимок тома (места почти не занимает); ext4 - копия "
                                           "файлов rsync (первая занимает место всех файлов, следующие - только "
                                           "изменения). Снимки лежат на том же диске в каталоге .dno-snapshots."));
    hint->setWordWrap(true);
    form->addRow(hint);
    auto *buttons = new QDialogButtonBox;
    QPushButton *ok = buttons->addButton(QStringLiteral("Создать"), QDialogButtonBox::AcceptRole);
    buttons->addButton(QStringLiteral("Отмена"), QDialogButtonBox::RejectRole);
    form->addRow(buttons);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    auto sync = [=] { ok->setEnabled(root->isChecked() || home->isChecked()); };
    connect(root, &QCheckBox::toggled, &dialog, sync);
    connect(home, &QCheckBox::toggled, &dialog, sync);
    sync();
    if (dialog.exec() != QDialog::Accepted)
        return;
    m_createTargets.clear();
    if (root->isChecked())
        m_createTargets.append(QStringLiteral("root"));
    if (home->isChecked())
        m_createTargets.append(QStringLiteral("home"));
    runAction(QStringLiteral("create"), QJsonObject{{QStringLiteral("name"), name->text().trimmed()},
                                                    {QStringLiteral("comment"), comment->text().trimmed()},
                                                    {QStringLiteral("targets"), QJsonArray::fromStringList(m_createTargets)}});
}

void SnapshotsDialog::restoreClicked()
{
    const QJsonArray items = choiceItems();
    int roots = 0;
    int homes = 0;
    for (const QJsonValue &value : items) {
        roots += value.toObject().contains(QStringLiteral("root")) ? 1 : 0;
        homes += value.toObject().contains(QStringLiteral("home")) ? 1 : 0;
    }
    if (items.isEmpty())
        return;
    QString text = QStringLiteral("Восстановить выбранные снимки на %1 хостах?\n").arg(items.size());
    if (roots)
        text += QStringLiteral("\n/ - на %1 хостах: система вернётся к состоянию снимка.").arg(roots);
    if (homes)
        text += QStringLiteral("\n/home - на %1 хостах: файлы пользователей будут заменены содержимым снимка, "
                               "всё созданное после снимка пропадёт.").arg(homes);
    if (homes) {
        // Кто в системе - по последнему поиску.
        QStringList present;
        for (const QJsonValue &value : items) {
            const QJsonObject item = value.toObject();
            if (!item.contains(QStringLiteral("home")))
                continue;
            const QString iid = item.value(QStringLiteral("iid")).toString();
            for (const auto &user : m_hosts.value(iid).users) {
                if (user.second)
                    present.append(QStringLiteral("%1: %2").arg(hostName(iid), user.first));
            }
        }
        if (m_logoutAction->isChecked())
            text += QStringLiteral("\n\nПеред восстановлением /home пользователи, вошедшие в систему за компьютером, "
                                   "будут выведены из неё: несохранённые данные в открытых программах пропадут.");
        else
            text += QStringLiteral("\n\nСеансы пользователей не завершаются: программы, открытые во время "
                                   "восстановления, могут испортить восстановленные файлы.");
        if (!present.isEmpty())
            text += QStringLiteral("\nСейчас в системе: %1.").arg(present.join(QStringLiteral(", ")));
    }
    text += m_rebootAction->isChecked() ? QStringLiteral("\n\nПосле восстановления хосты перезагрузятся.")
                                       : QStringLiteral("\n\nВосстановление подействует после перезагрузки хостов.");
    QMessageBox box(QMessageBox::Warning, QStringLiteral("Восстановление снимков"), text, QMessageBox::NoButton, this);
    QPushButton *yes = box.addButton(QStringLiteral("Восстановить"), QMessageBox::AcceptRole);
    box.addButton(QStringLiteral("Отмена"), QMessageBox::RejectRole);
    box.exec();
    if (box.clickedButton() != yes)
        return;
    runAction(QStringLiteral("restore"), QJsonObject{{QStringLiteral("reboot"), m_rebootAction->isChecked()},
                                                     {QStringLiteral("logout"), m_logoutAction->isChecked()}});
}

void SnapshotsDialog::deleteClicked()
{
    const QJsonArray items = choiceItems();
    if (items.isEmpty())
        return;
    int count = 0;
    for (const QJsonValue &value : items)
        count += int(value.toObject().size()) - 1;
    QMessageBox box(QMessageBox::Question, QStringLiteral("Удаление снимков"),
                    QStringLiteral("Удалить выбранные снимки (%1) на %2 хостах?").arg(count).arg(items.size()),
                    QMessageBox::NoButton, this);
    QPushButton *yes = box.addButton(QStringLiteral("Удалить"), QMessageBox::AcceptRole);
    box.addButton(QStringLiteral("Отмена"), QMessageBox::RejectRole);
    box.exec();
    if (box.clickedButton() != yes)
        return;
    runAction(QStringLiteral("delete"));
}

void SnapshotsDialog::backupClicked()
{
    QDialog dialog(this);
    dialog.setWindowTitle(QStringLiteral("Сохранить папки пользователей"));
    dialog.setMinimumWidth(560);
    auto *form = new QFormLayout(&dialog);
    auto *directory = new QLineEdit(QDir::toNativeSeparators(m_archiveDir));
    auto *browse = new QPushButton(QStringLiteral("Обзор…"));
    auto *row = new QHBoxLayout;
    row->addWidget(directory, 1);
    row->addWidget(browse);
    form->addRow(QStringLiteral("Каталог:"), row);
    auto *skip = new QCheckBox(QStringLiteral("Без кэша, корзины и миниатюр (~/.cache, корзина, ~/.thumbnails)"));
    skip->setChecked(m_skipCache);
    form->addRow(QString(), skip);
    int all = 0;
    QStringList chosen;
    for (const QString &iid : checkedIids()) {
        if (userChoice(iid) == QLatin1String("*"))
            ++all;
        else
            chosen.append(QStringLiteral("%1: %2").arg(hostName(iid), userChoice(iid)));
    }
    QString who = all ? QStringLiteral("Все пользователи - на %1 хостах").arg(all) : QString();
    if (!chosen.isEmpty())
        who += (who.isEmpty() ? QString() : QStringLiteral("; ")) + chosen.join(QStringLiteral(", "));
    auto *users = new QLabel(who);
    users->setWordWrap(true);
    form->addRow(QStringLiteral("Чьи папки:"), users);
    auto *hint = new QLabel(QStringLiteral("Для каждого пользователя создаётся архив "
                                           "<каталог>/<хост>/<пользователь>_<дата>.tar.gz (права, ACL и "
                                           "расширенные атрибуты сохраняются) и рядом описание .json. "
                                           "Пользователей выбирают в столбце «Пользователи» после «%1».")
                                .arg(m_scanButton->text()));
    hint->setWordWrap(true);
    form->addRow(hint);
    auto *buttons = new QDialogButtonBox;
    QPushButton *ok = buttons->addButton(QStringLiteral("Сохранить"), QDialogButtonBox::AcceptRole);
    buttons->addButton(QStringLiteral("Отмена"), QDialogButtonBox::RejectRole);
    form->addRow(buttons);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    connect(browse, &QPushButton::clicked, &dialog, [&dialog, directory] {
        const QString path = QFileDialog::getExistingDirectory(&dialog, QStringLiteral("Каталог архивов"), directory->text());
        if (!path.isEmpty())
            directory->setText(QDir::toNativeSeparators(path));
    });
    auto sync = [=] { ok->setEnabled(QDir::isAbsolutePath(directory->text().trimmed())); };
    connect(directory, &QLineEdit::textChanged, &dialog, sync);
    sync();
    if (dialog.exec() != QDialog::Accepted)
        return;
    m_archiveDir = QDir::cleanPath(QDir::fromNativeSeparators(directory->text().trimmed()));
    m_skipCache = skip->isChecked();
    runAction(QStringLiteral("backup"), QJsonObject{{QStringLiteral("directory"), QDir::toNativeSeparators(m_archiveDir)},
                                                    {QStringLiteral("skip_cache"), m_skipCache}});
}

ProfileDeployDialog *SnapshotsDialog::createDeployDialog(QWidget *parent)
{
    return new ProfileDeployDialog(m_connection, m_archiveDir, int(checkedIids().size()), parent);
}

void SnapshotsDialog::deployClicked()
{
    ProfileDeployDialog *dialog = createDeployDialog(this);
    const int result = dialog->exec();
    const QString action = dialog->action();
    const QJsonObject options = dialog->options();
    const QString where = action == QLatin1String("skel") ? QStringLiteral("/etc/skel")
                                                          : QStringLiteral("папку пользователя %1").arg(dialog->user());
    const QString title = dialog->archiveTitle();
    m_archiveDir = QDir::cleanPath(QDir::fromNativeSeparators(dialog->directory()));
    const bool replace = dialog->mode() == QLatin1String("replace");
    const QString session = dialog->sessionPolicy();
    delete dialog;
    if (result != QDialog::Accepted)
        return;
    const int hosts = int(checkedIids().size());
    QString text = QStringLiteral("Развернуть архив %1 в %2 на %3 хостах?\n\n").arg(title, where).arg(hosts);
    text += replace ? QStringLiteral("Папка будет заменена содержимым архива целиком: файлы, которых нет в архиве, пропадут.")
                    : QStringLiteral("Файлы архива заменят одноимённые файлы папки, остальные файлы останутся.");
    if (action == QLatin1String("skel"))
        text += QStringLiteral("\n/etc/skel - шаблон папки новых пользователей: существующих пользователей это не меняет.");
    else if (session == QLatin1String("logout"))
        text += QStringLiteral("\nЕсли пользователь сейчас в системе за компьютером, его сеанс будет завершён: "
                               "несохранённые данные в открытых программах пропадут.");
    else if (session == QLatin1String("force"))
        text += QStringLiteral("\nЕсли пользователь сейчас в системе, его программы могут перезаписать развёрнутые файлы.");
    QMessageBox box(QMessageBox::Warning, QStringLiteral("Развёртывание папки"), text, QMessageBox::NoButton, this);
    QPushButton *yes = box.addButton(QStringLiteral("Развернуть"), QMessageBox::AcceptRole);
    box.addButton(QStringLiteral("Отмена"), QMessageBox::RejectRole);
    box.exec();
    if (box.clickedButton() != yes)
        return;
    runAction(action, options);
}

// --- Окно развёртывания ----------------------------------------------------------------------

ProfileDeployDialog::ProfileDeployDialog(CoreConnection *connection, const QString &directory, int hosts, QWidget *parent)
    : QDialog(parent), m_connection(connection)
{
    setWindowTitle(QStringLiteral("Развернуть папку пользователя"));
    setSizeGripEnabled(true);
    resize(760, 560);
    auto *layout = new QVBoxLayout(this);
    auto *row = new QHBoxLayout;
    row->addWidget(new QLabel(QStringLiteral("Каталог архивов:")));
    m_directory = new QLineEdit(QDir::toNativeSeparators(directory));
    m_directory->setCursorPosition(0);
    row->addWidget(m_directory, 1);
    auto *browse = new QPushButton(QStringLiteral("Обзор…"));
    auto *refresh = new QPushButton(icons::icon(QStringLiteral("menu_refresh")), QString());
    refresh->setToolTip(QStringLiteral("Перечитать каталог"));
    row->addWidget(browse);
    row->addWidget(refresh);
    layout->addLayout(row);
    m_archives = new QTreeWidget;
    m_archives->setRootIsDecorated(false);
    m_archives->setHeaderLabels({QStringLiteral("Хост"), QStringLiteral("Пользователь"), QStringLiteral("Сохранено"),
                                 QStringLiteral("Размер архива")});
    m_archives->header()->resizeSection(0, 200);
    m_archives->header()->resizeSection(1, 160);
    m_archives->header()->resizeSection(2, 150);
    layout->addWidget(m_archives, 1);
    auto *actions = new QHBoxLayout;
    m_remove = new QPushButton(QStringLiteral("Удалить архив"));
    actions->addWidget(m_remove);
    actions->addStretch(1);
    layout->addLayout(actions);

    auto *where = new QGroupBox(QStringLiteral("Куда"));
    auto *whereLayout = new QFormLayout(where);
    m_toUser = new QRadioButton(QStringLiteral("В домашнюю папку пользователя:"));
    m_user = new QLineEdit;
    m_user->setPlaceholderText(QStringLiteral("имя пользователя на хостах"));
    whereLayout->addRow(m_toUser, m_user);
    m_skel = new QRadioButton(QStringLiteral("В /etc/skel (шаблон папки новых пользователей)"));
    whereLayout->addRow(m_skel);
    m_toUser->setChecked(true);
    layout->addWidget(where);
    auto *how = new QGroupBox(QStringLiteral("Как"));
    auto *howLayout = new QVBoxLayout(how);
    m_replace = new QRadioButton(QStringLiteral("Заменить папку целиком (лишние файлы пропадут)"));
    m_merge = new QRadioButton(QStringLiteral("Добавить и заменить файлы архива, остальные оставить"));
    m_replace->setChecked(true);
    m_session = new QComboBox;
    m_session->addItem(QStringLiteral("Завершить его сеанс, затем развернуть"), QStringLiteral("logout"));
    m_session->addItem(QStringLiteral("Не разворачивать на этом хосте"), QStringLiteral("refuse"));
    m_session->addItem(QStringLiteral("Развернуть, не завершая сеанс (не рекомендуется)"), QStringLiteral("force"));
    m_session->setToolTip(QStringLiteral("Программы открытого сеанса держат файлы папки, пишут в них во время "
                                         "развёртывания и при выходе перезаписывают развёрнутые настройки. "
                                         "Завершаются сеансы за компьютером; если остался сеанс SSH, хост отказывает"));
    auto *sessionRow = new QHBoxLayout;
    sessionRow->addWidget(new QLabel(QStringLiteral("Если пользователь в системе:")));
    sessionRow->addWidget(m_session, 1);
    howLayout->addWidget(m_replace);
    howLayout->addWidget(m_merge);
    howLayout->addLayout(sessionRow);
    layout->addWidget(how);
    m_info = new QLabel;
    m_info->setWordWrap(true);
    layout->addWidget(m_info);
    auto *buttons = new QDialogButtonBox;
    m_deploy = buttons->addButton(QStringLiteral("Развернуть на %1 хостах").arg(hosts), QDialogButtonBox::AcceptRole);
    buttons->addButton(QStringLiteral("Отмена"), QDialogButtonBox::RejectRole);
    layout->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    connect(browse, &QPushButton::clicked, this, [this] {
        const QString path = QFileDialog::getExistingDirectory(this, QStringLiteral("Каталог архивов"), m_directory->text());
        if (!path.isEmpty()) {
            m_directory->setText(QDir::toNativeSeparators(path));
            reload();
        }
    });
    connect(refresh, &QPushButton::clicked, this, &ProfileDeployDialog::reload);
    connect(m_directory, &QLineEdit::returnPressed, this, &ProfileDeployDialog::reload);
    connect(m_archives, &QTreeWidget::currentItemChanged, this, [this] {
        // Имя пользователя из архива, пока его не правили руками.
        if (m_user->text() == m_userEdited)
            m_user->setText(archiveUser());
        m_userEdited = m_user->text();
        updateState();
    });
    connect(m_user, &QLineEdit::textChanged, this, &ProfileDeployDialog::updateState);
    connect(m_toUser, &QRadioButton::toggled, this, &ProfileDeployDialog::updateState);
    connect(m_remove, &QPushButton::clicked, this, &ProfileDeployDialog::deleteSelected);
    updateState();
    reload();
}

void ProfileDeployDialog::reload()
{
    m_archives->clear();
    m_info->setText(QStringLiteral("Чтение каталога…"));
    m_connection->request("GET", QStringLiteral("/snapshots/archives"), QJsonValue(),
                          {{QStringLiteral("directory"), directory()}}, this, [this](const ApiResult &result) {
                              if (!result.ok) {
                                  m_info->setText(result.message);
                                  emit loaded();
                                  return;
                              }
                              for (const QJsonValue &value : result.data.toObject().value(QStringLiteral("items")).toArray()) {
                                  const QJsonObject entry = value.toObject();
                                  auto *item = new QTreeWidgetItem(m_archives);
                                  item->setText(0, str(entry, "host"));
                                  item->setText(1, str(entry, "user"));
                                  item->setText(2, dateText(entry.value(QStringLiteral("created")).toDouble()));
                                  item->setText(3, sizeText(entry.value(QStringLiteral("archive_bytes")).toDouble()));
                                  item->setToolTip(0, QDir::toNativeSeparators(str(entry, "path")));
                                  item->setData(0, Qt::UserRole, str(entry, "path"));
                                  item->setData(1, Qt::UserRole, str(entry, "user"));
                              }
                              if (m_archives->topLevelItemCount() > 0)
                                  m_archives->setCurrentItem(m_archives->topLevelItem(0));
                              updateState();
                              emit loaded();
                          });
}

void ProfileDeployDialog::deleteSelected()
{
    const QString path = archive();
    if (path.isEmpty())
        return;
    if (QMessageBox::question(this, windowTitle(), QStringLiteral("Удалить архив %1?").arg(archiveTitle()),
                              QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes)
        return;
    m_connection->request("POST", QStringLiteral("/snapshots/archives/delete"),
                          QJsonObject{{QStringLiteral("paths"), QJsonArray{path}}}, {}, this,
                          [this](const ApiResult &result) {
                              if (!result.ok)
                                  m_info->setText(result.message);
                              reload();
                          });
}

void ProfileDeployDialog::updateState()
{
    const bool chosen = !archive().isEmpty();
    const bool toUser = m_toUser->isChecked();
    m_user->setEnabled(toUser);
    m_session->setEnabled(toUser);
    m_remove->setEnabled(chosen);
    const bool userOk = !toUser || !m_user->text().trimmed().isEmpty();
    m_deploy->setEnabled(chosen && userOk);
    if (chosen)
        m_info->setText(toUser ? QStringLiteral("Файлы получат владельца - пользователя %1 на каждом хосте.")
                                     .arg(m_user->text().trimmed())
                               : QStringLiteral("Файлы /etc/skel принадлежат root; новые пользователи получат копию."));
    else if (m_archives->topLevelItemCount() == 0)
        m_info->setText(QStringLiteral("В каталоге нет архивов: сначала сохраните папки: «Папки пользователей» > «Сохранить на этот компьютер…»."));
}

QString ProfileDeployDialog::directory() const
{
    return m_directory->text().trimmed();
}

QString ProfileDeployDialog::archive() const
{
    const QTreeWidgetItem *item = m_archives->currentItem();
    return item ? item->data(0, Qt::UserRole).toString() : QString();
}

QString ProfileDeployDialog::archiveUser() const
{
    const QTreeWidgetItem *item = m_archives->currentItem();
    return item ? item->data(1, Qt::UserRole).toString() : QString();
}

QString ProfileDeployDialog::archiveTitle() const
{
    const QTreeWidgetItem *item = m_archives->currentItem();
    return item ? QStringLiteral("«%1» (%2, %3)").arg(item->text(1), item->text(0), item->text(2)) : QString();
}

QString ProfileDeployDialog::action() const
{
    return m_skel->isChecked() ? QStringLiteral("skel") : QStringLiteral("deploy");
}

QString ProfileDeployDialog::user() const
{
    return m_user->text().trimmed();
}

QString ProfileDeployDialog::mode() const
{
    return m_merge->isChecked() ? QStringLiteral("merge") : QStringLiteral("replace");
}

QString ProfileDeployDialog::sessionPolicy() const
{
    return m_session->currentData().toString();
}

bool ProfileDeployDialog::force() const
{
    return sessionPolicy() == QLatin1String("force");
}

bool ProfileDeployDialog::logout() const
{
    return sessionPolicy() == QLatin1String("logout");
}

QJsonObject ProfileDeployDialog::options() const
{
    QJsonObject options{{QStringLiteral("archive"), archive()}, {QStringLiteral("mode"), mode()}};
    if (action() == QLatin1String("deploy")) {
        options.insert(QStringLiteral("user"), user());
        options.insert(QStringLiteral("force"), force());
        options.insert(QStringLiteral("logout"), logout());
    }
    return options;
}

// --- События ------------------------------------------------------------------------------

void SnapshotsDialog::handleEvent(const QString &type, const QJsonObject &data)
{
    if (m_runId.isEmpty() || str(data, "client_id") != m_connection->clientId() || str(data, "run_id") != m_runId)
        return;
    if (type == QLatin1String("snapshots.hosts")) {
        for (const QJsonValue &value : data.value(QStringLiteral("items")).toArray())
            applyHost(value.toObject());
        updateProgress();
    } else if (type == QLatin1String("snapshots.log")) {
        for (const QJsonValue &value : data.value(QStringLiteral("entries")).toArray()) {
            const QJsonObject entry = value.toObject();
            m_log->appendPlainText(QStringLiteral("[%1] %2").arg(str(entry, "host"), str(entry, "message")));
        }
    } else if (type == QLatin1String("snapshots.finished")) {
        onFinished(data);
    }
}

void SnapshotsDialog::applyHost(const QJsonObject &item)
{
    const QString iid = str(item, "iid");
    if (iid.isEmpty())
        return;
    SnapshotHost &host = m_hosts[iid];
    if (item.contains(QStringLiteral("state")))
        host.state = str(item, "state");
    if (item.contains(QStringLiteral("phase")))
        host.phase = str(item, "phase");
    if (item.contains(QStringLiteral("error")))
        host.error = str(item, "error");
    if (item.contains(QStringLiteral("percent"))) {
        const QJsonValue percent = item.value(QStringLiteral("percent"));
        host.percent = percent.isDouble() ? percent.toDouble() : -1;
    }
    if (item.contains(QStringLiteral("cancellable")))
        host.cancellable = item.value(QStringLiteral("cancellable")).toBool(true);
    if (item.contains(QStringLiteral("warnings"))) {
        host.warnings.clear();
        for (const QJsonValue &warning : item.value(QStringLiteral("warnings")).toArray())
            host.warnings.append(warning.toString());
    }
    if (item.value(QStringLiteral("scan")).isObject())
        applyScan(host, item.value(QStringLiteral("scan")).toObject());
    // Выбор, которого больше нет (снимок удалён), снимается.
    QHash<QString, QString> &chosen = m_choices[iid];
    for (const QString &target : chosen.keys()) {
        if (!snapshotIds(iid, target).contains(chosen.value(target)))
            chosen.remove(target);
    }
    if (chosen.isEmpty())
        m_choices.remove(iid);
    if (host.scanned && m_userChoices.contains(iid)) {
        bool present = false;
        for (const auto &user : std::as_const(host.users))
            present = present || user.first == m_userChoices.value(iid);
        if (!present)
            m_userChoices.remove(iid);
    }
    updateRow(iid);
    updateButtons();
}

void SnapshotsDialog::applyScan(SnapshotHost &host, const QJsonObject &scan)
{
    host.scanned = true;
    host.targets.clear();
    for (const QJsonValue &value : scan.value(QStringLiteral("targets")).toArray()) {
        const QJsonObject object = value.toObject();
        SnapshotTarget target;
        target.target = str(object, "target");
        target.path = str(object, "path");
        target.fstype = str(object, "fstype");
        target.backend = str(object, "backend");
        target.method = str(object, "method");
        target.store = str(object, "store");
        target.reason = str(object, "reason");
        target.supported = object.value(QStringLiteral("supported")).toBool();
        target.pendingReboot = object.value(QStringLiteral("pending_reboot")).toBool();
        target.free = object.value(QStringLiteral("free")).toDouble(-1);
        for (const QJsonValue &warning : object.value(QStringLiteral("warnings")).toArray())
            target.warnings.append(warning.toString());
        for (const QJsonValue &snapshot : object.value(QStringLiteral("snapshots")).toArray()) {
            const QJsonObject entry = snapshot.toObject();
            target.snapshots.append({str(entry, "id"), str(entry, "name"), str(entry, "comment"), str(entry, "kind"),
                                     str(entry, "restored_from"), entry.value(QStringLiteral("created")).toDouble(),
                                     entry.value(QStringLiteral("mounted")).toBool()});
        }
        if (!target.target.isEmpty())
            host.targets.insert(target.target, target);
    }
    host.users.clear();
    for (const QJsonValue &value : scan.value(QStringLiteral("users")).toArray()) {
        const QJsonObject user = value.toObject();
        if (!str(user, "name").isEmpty())
            host.users.append({str(user, "name"), user.value(QStringLiteral("logged_in")).toBool()});
    }
}

void SnapshotsDialog::onFinished(const QJsonObject &data)
{
    const int ok = data.value(QStringLiteral("ok")).toInt();
    const int failed = data.value(QStringLiteral("failed")).toInt();
    QString text = QStringLiteral("Готово: успешно %1, с ошибками %2").arg(ok).arg(failed);
    if (data.value(QStringLiteral("aborted")).toBool())
        text = QStringLiteral("Прервано: успешно %1, не выполнено %2").arg(ok).arg(failed);
    if (m_runAction == QLatin1String("backup") && ok > 0)
        text += QStringLiteral(". Архивы: %1").arg(QDir::toNativeSeparators(m_archiveDir));
    m_status->setText(text);
    m_log->appendPlainText(text);
    updateProgress();
    m_runId.clear();
    setRunning(false);
}

// --- Окно ---------------------------------------------------------------------------------

bool SnapshotsDialog::confirmClose()
{
    if (m_closing)
        return false;
    // Выход из программы не спрашивает: операции на хостах от окна не зависят.
    if (!m_running || m_runAction == QLatin1String("scan") || qApp->property("dnoQuitting").toBool())
        return true;
    return QMessageBox::question(this, QStringLiteral("Снимки ФС"),
                                 QStringLiteral("Операции на хостах продолжатся без окна, их итог покажет следующий поиск. Закрыть окно?"),
                                 QMessageBox::Yes | QMessageBox::No, QMessageBox::No) == QMessageBox::Yes;
}

void SnapshotsDialog::shutdownRun()
{
    // Поиск прерывается; операции на хостах продолжаются (ядро доводит наблюдение само).
    if (m_running && m_runAction == QLatin1String("scan"))
        abortRun();
    m_running = false;
    m_runId.clear();
}

void SnapshotsDialog::reject()
{
    if (!confirmClose())
        return;
    m_closing = true;
    shutdownRun();
    saveState();
    m_closing = false;
    QDialog::reject();
}

void SnapshotsDialog::closeEvent(QCloseEvent *event)
{
    if (!confirmClose()) {
        event->ignore();
        return;
    }
    m_closing = true;
    shutdownRun();
    saveState();
    m_closing = false;
    event->accept();
}

void SnapshotsDialog::setMode(Mode mode)
{
    m_mode = mode;
    const bool snapshots = mode != ProfilesMode;
    const bool profiles = mode != SnapshotsMode;
    m_snapshotsButton->setVisible(snapshots);
    m_profilesButton->setVisible(profiles);
    m_tree->setColumnHidden(FsColumn, !snapshots);
    m_tree->setColumnHidden(RootColumn, !snapshots);
    m_tree->setColumnHidden(HomeColumn, !snapshots);
    m_tree->setColumnHidden(UsersColumn, !profiles);
    // Поиск один и тот же (снимки и пользователи хоста), подпись - по варианту.
    if (mode == ProfilesMode) {
        m_scanButton->setText(QStringLiteral("Найти пользователей"));
        m_scanButton->setToolTip(QStringLiteral("Показать пользователей отмеченных хостов"));
    } else {
        m_scanButton->setText(QStringLiteral("Найти снимки"));
        m_scanButton->setToolTip(QStringLiteral("Показать снимки / и /home на отмеченных хостах"));
    }
    if (!m_running)
        m_status->setText(QStringLiteral("Отметьте хосты и нажмите «%1»").arg(m_scanButton->text()));
    setWindowTitle(mode == ProfilesMode    ? QStringLiteral("Снимки ФС: папки пользователей")
                   : mode == SnapshotsMode ? QStringLiteral("Снимки ФС: снимки / и /home")
                                           : QStringLiteral("Снимки ФС"));
}

void SnapshotsDialog::setEmbedded()
{
    m_embedded = true;
    setWindowFlags(Qt::Widget);
    setWindowState(Qt::WindowNoState);
    setSizeGripEnabled(false);
    // Поля даёт окно-владелец.
    if (layout())
        layout()->setContentsMargins(0, 0, 0, 0);
    // QDialog::showEvent иначе двигает виджет, как окно, к центру родителя.
    setAttribute(Qt::WA_Moved);
    // Минимальный размер задаёт окно-владелец.
    setMinimumSize(0, 0);
    // «Закрыть» и «Назад» - у окна-владельца, строку состояния оно забирает к себе.
    m_buttonBox->hide();
}

void SnapshotsDialog::saveState()
{
    if (!m_embedded)
        m_settings->setValue(QStringLiteral("geometry"), saveGeometry());
    m_settings->setValue(QStringLiteral("splitter"), m_splitter->saveState());
    m_settings->setValue(QStringLiteral("header_v2"), m_tree->header()->saveState());
    m_settings->setValue(QStringLiteral("reboot"), m_rebootAction->isChecked());
    m_settings->setValue(QStringLiteral("logout"), m_logoutAction->isChecked());
    m_settings->setValue(QStringLiteral("create_targets"), m_createTargets.join(QLatin1Char(',')));
    m_settings->setValue(QStringLiteral("archive_dir"), m_archiveDir);
    m_settings->setValue(QStringLiteral("skip_cache"), m_skipCache);
}

void SnapshotsDialog::restoreState()
{
    const QByteArray geometry = m_settings->value(QStringLiteral("geometry")).toByteArray();
    if (!geometry.isEmpty())
        restoreGeometry(geometry);
    const QByteArray splitter = m_settings->value(QStringLiteral("splitter")).toByteArray();
    if (!splitter.isEmpty())
        m_splitter->restoreState(splitter);
    QHeaderView *header = m_tree->header();
    header->setStretchLastSection(true);
    const QByteArray headerState = m_settings->value(QStringLiteral("header_v2")).toByteArray();
    if (headerState.isEmpty() || !header->restoreState(headerState)) {
        const int widths[] = {220, 80, 155, 155, 115, 150};
        for (int column = 0; column < 6; ++column)
            header->resizeSection(column, widths[column]);
    }
    // Скрытые столбцы задаёт вариант окна (setMode), а не сохранённый вид.
    for (int column = 0; column < ColumnCount; ++column)
        header->setSectionHidden(column, false);
    m_rebootAction->setChecked(m_settings->value(QStringLiteral("reboot"), true).toBool());
    m_logoutAction->setChecked(m_settings->value(QStringLiteral("logout"), true).toBool());
    QStringList targets;
    for (const QString &target : m_settings->value(QStringLiteral("create_targets")).toString().split(QLatin1Char(','))) {
        if (target == QLatin1String("root") || target == QLatin1String("home"))
            targets.append(target);
    }
    if (!targets.isEmpty())
        m_createTargets = targets;
    m_archiveDir = m_settings->value(QStringLiteral("archive_dir")).toString();
    if (m_archiveDir.isEmpty())
        m_archiveDir = QDir(QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation))
                           .filePath(QStringLiteral("Папки пользователей"));
    m_skipCache = m_settings->value(QStringLiteral("skip_cache"), true).toBool();
}

} // namespace dno
