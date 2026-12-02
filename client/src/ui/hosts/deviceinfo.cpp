#include "ui/hosts/deviceinfo.h"

#include "core/coreconnection.h"
#include "ui/common/icons.h"
#include "ui/common/viewstate.h"

#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QDateTime>
#include <QEvent>
#include <QFileDialog>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QItemSelectionModel>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QProgressBar>
#include <QPushButton>
#include <QResizeEvent>
#include <QScreen>
#include <QScrollBar>
#include <QShortcut>
#include <QSplitter>
#include <QTableView>
#include <QTextBrowser>
#include <QTimer>
#include <QToolButton>
#include <QTreeWidget>
#include <QVBoxLayout>

#include <functional>

namespace dno {

namespace {

const QString SummaryKey = QStringLiteral("__summary__");
const QString GroupPrefix = QStringLiteral("__group__:");

bool goodStatus(const QString &status)
{
    return status == QLatin1String("complete") || status == QLatin1String("no_data");
}

QJsonObject cell(const QString &text)
{
    return {{QStringLiteral("display"), text}, {QStringLiteral("value"), text}};
}

QJsonArray pair(const QString &key, const QString &value)
{
    return {cell(key), cell(value)};
}

QStringList strings(const QJsonValue &value)
{
    QStringList out;
    for (const QJsonValue &item : value.toArray())
        out << item.toString();
    return out;
}

// Значения как у csv.writer: поле с разделителем, кавычкой или переводом строки - в кавычках.
QString tsvField(const QString &text)
{
    if (!text.contains(QLatin1Char('\t')) && !text.contains(QLatin1Char('"')) && !text.contains(QLatin1Char('\n'))
        && !text.contains(QLatin1Char('\r')))
        return text;
    QString quoted = text;
    quoted.replace(QLatin1Char('"'), QStringLiteral("\"\""));
    return QLatin1Char('"') + quoted + QLatin1Char('"');
}

int problemCount(const QJsonObject &snapshot)
{
    const QJsonObject categories = snapshot.value(QStringLiteral("categories")).toObject();
    int count = 0;
    for (const QString &name : strings(snapshot.value(QStringLiteral("expected_categories")))) {
        if (!categories.contains(name) || !goodStatus(categories.value(name).toObject().value(QStringLiteral("status")).toString()))
            ++count;
    }
    return count;
}

} // namespace

QString deviceInfoStatusLabel(const QString &status)
{
    static const QHash<QString, QString> labels{
        {QStringLiteral("idle"), QStringLiteral("Не запрашивалось")},
        {QStringLiteral("connecting"), QStringLiteral("Подключение")},
        {QStringLiteral("collecting"), QStringLiteral("Сбор")},
        {QStringLiteral("complete"), QStringLiteral("Готово")},
        {QStringLiteral("partial"), QStringLiteral("Частичные данные")},
        {QStringLiteral("failed"), QStringLiteral("Ошибка")},
        {QStringLiteral("cancelling"), QStringLiteral("Отмена")},
        {QStringLiteral("cancelled"), QStringLiteral("Отменено")},
        {QStringLiteral("unsupported"), QStringLiteral("Не поддерживается")},
        {QStringLiteral("permission_denied"), QStringLiteral("Нет прав")},
        {QStringLiteral("no_data"), QStringLiteral("Объекты не найдены")},
        {QStringLiteral("timeout"), QStringLiteral("Истекло время")},
        {QStringLiteral("truncated"), QStringLiteral("Вывод усечён")},
    };
    return labels.value(status, status);
}

// --- Модель таблицы -------------------------------------------------------------------------------

void DeviceInfoTableModel::setRows(const QStringList &columns, const QJsonArray &rows)
{
    beginResetModel();
    m_columns = columns;
    m_rows = rows;
    endResetModel();
}

int DeviceInfoTableModel::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : int(m_rows.size());
}

int DeviceInfoTableModel::columnCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : int(m_columns.size());
}

QVariant DeviceInfoTableModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() >= m_rows.size() || index.column() >= m_columns.size())
        return {};
    const QJsonObject value = m_rows.at(index.row()).toArray().at(index.column()).toObject();
    const QString display = value.value(QStringLiteral("display")).toString();
    if (role == Qt::DisplayRole || role == Qt::ToolTipRole)
        return display;
    if (role == Qt::BackgroundRole && !m_query.isEmpty() && display.contains(m_query, Qt::CaseInsensitive))
        return QBrush(QColor(220, 180, 40, 65));
    return {};
}

QVariant DeviceInfoTableModel::headerData(int section, Qt::Orientation orientation, int role) const
{
    if (role != Qt::DisplayRole)
        return {};
    if (orientation == Qt::Horizontal)
        return section < m_columns.size() ? QVariant(m_columns.at(section)) : QVariant();
    return section + 1;
}

bool DeviceInfoTableModel::lessThan(const QModelIndex &left, const QModelIndex &right) const
{
    auto key = [this](const QModelIndex &index) -> QPair<int, QJsonValue> {
        const QJsonValue value = m_rows.at(index.row()).toArray().at(index.column()).toObject().value(QStringLiteral("value"));
        if (value.isNull() || value.isUndefined())
            return {2, QJsonValue(QString())};
        if (value.isDouble())
            return {0, value};
        return {1, QJsonValue(value.toVariant().toString().toCaseFolded())};
    };
    const auto a = key(left);
    const auto b = key(right);
    if (a.first != b.first)
        return a.first < b.first;
    if (a.first == 0)
        return a.second.toDouble() < b.second.toDouble();
    return a.second.toString() < b.second.toString();
}

DeviceInfoFilter::DeviceInfoFilter(QObject *parent) : QSortFilterProxyModel(parent)
{
    setFilterKeyColumn(-1);
    setFilterCaseSensitivity(Qt::CaseInsensitive);
}

bool DeviceInfoFilter::lessThan(const QModelIndex &left, const QModelIndex &right) const
{
    if (auto *model = qobject_cast<DeviceInfoTableModel *>(sourceModel()))
        return model->lessThan(left, right);
    return QSortFilterProxyModel::lessThan(left, right);
}

// --- Окно -------------------------------------------------------------------------------------------

DeviceInfoDialog::DeviceInfoDialog(CoreConnection *connection, const QString &iid, const QJsonObject &host, bool online,
                                   QWidget *parent)
    : QDialog(parent), m_connection(connection), m_iid(iid), m_host(host), m_online(online)
{
    setAttribute(Qt::WA_DeleteOnClose);
    setWindowTitle(QStringLiteral("Информация об устройстве - %1").arg(host.value(QStringLiteral("name")).toString()));
    setSizeGripEnabled(true);
    m_fitTimer = new QTimer(this);
    m_fitTimer->setSingleShot(true);
    connect(m_fitTimer, &QTimer::timeout, this, &DeviceInfoDialog::fitColumns);
    buildUi();
    m_renderTimer = new QTimer(this);
    m_renderTimer->setSingleShot(true);
    m_renderTimer->setInterval(50);
    connect(m_renderTimer, &QTimer::timeout, this, &DeviceInfoDialog::render);
    m_startTimer = new QTimer(this);
    m_startTimer->setSingleShot(true);
    m_startTimer->setInterval(100);
    connect(m_startTimer, &QTimer::timeout, this, &DeviceInfoDialog::startFetch);
    restoreGeometryState();
    // Каталог разделов и кэш ядра, затем полный сбор.
    m_connection->get(QStringLiteral("/device-info/catalog"), this, [this](const ApiResult &result) {
        if (!result.ok)
            return;
        m_catalog = result.object();
        populateTree(m_catalog);
        m_connection->get(QStringLiteral("/hosts/%1/device-info").arg(m_iid), this, [this](const ApiResult &cached) {
            if (cached.ok) {
                m_endpoint = cached.object().value(QStringLiteral("endpoint")).toString();
                const QJsonValue snapshot = cached.object().value(QStringLiteral("snapshot"));
                if (snapshot.isObject()) {
                    m_snapshot = snapshot.toObject();
                    m_cacheRequestId = m_snapshot.value(QStringLiteral("request_id")).toString();
                    m_cacheFresh = cached.object().value(QStringLiteral("fresh")).toBool();
                }
            }
            m_loaded = true;
            render();
            emit ready();
            m_startTimer->start();
        });
    });
}

DeviceInfoDialog::~DeviceInfoDialog() = default;

void DeviceInfoDialog::buildUi()
{
    auto *layout = new QVBoxLayout(this);
    auto *title = new QLabel(QStringLiteral("%1 - %2").arg(m_host.value(QStringLiteral("name")).toString(),
                                                            m_host.value(QStringLiteral("host")).toString()));
    title->setTextFormat(Qt::PlainText);
    title->setWordWrap(true);
    layout->addWidget(title);
    auto *searchBar = new QHBoxLayout;
    m_search = new QLineEdit;
    m_search->setPlaceholderText(QStringLiteral("Поиск по свойствам и значениям…"));
    m_search->setClearButtonEnabled(true);
    m_search->setAccessibleName(QStringLiteral("Поиск информации об устройстве"));
    connect(m_search, &QLineEdit::textChanged, this, [this] {
        m_lastRender.clear();
        scheduleRender();
    });
    searchBar->addWidget(m_search, 1);
    m_everywhere = new QCheckBox(QStringLiteral("Во всех разделах"));
    connect(m_everywhere, &QCheckBox::toggled, this, [this] {
        m_lastRender.clear();
        scheduleRender();
    });
    searchBar->addWidget(m_everywhere);
    m_previousAction = new QAction(QStringLiteral("Предыдущий снимок (устарел)"), this);
    m_previousAction->setCheckable(true);
    connect(m_previousAction, &QAction::toggled, this, &DeviceInfoDialog::scheduleRender);
    layout->addLayout(searchBar);
    m_splitter = new QSplitter(Qt::Horizontal);
    m_tree = new QTreeWidget;
    m_tree->setHeaderHidden(true);
    m_tree->setAccessibleName(QStringLiteral("Разделы информации об устройстве"));
    m_tree->setMinimumWidth(120);
    connect(m_tree, &QTreeWidget::currentItemChanged, this, [this] {
        m_lastRender.clear();
        render();
    });
    m_tree->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_tree, &QTreeWidget::customContextMenuRequested, this, &DeviceInfoDialog::showTreeMenu);
    m_splitter->addWidget(m_tree);
    m_table = new QTableView;
    m_model = new DeviceInfoTableModel(this);
    m_proxy = new DeviceInfoFilter(this);
    m_proxy->setSourceModel(m_model);
    m_table->setModel(m_proxy);
    m_table->setAccessibleName(QStringLiteral("Данные выбранного раздела"));
    m_table->setSelectionBehavior(QAbstractItemView::SelectItems);
    m_table->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_table->setWordWrap(false);
    m_table->setAlternatingRowColors(true);
    m_table->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_table, &QTableView::customContextMenuRequested, this, &DeviceInfoDialog::showCopyMenu);
    m_table->verticalHeader()->hide();
    m_table->viewport()->installEventFilter(this);
    m_splitter->addWidget(m_table);
    layout->addWidget(m_splitter, 1);
    m_note = new QLabel;
    m_note->setTextFormat(Qt::PlainText);
    m_note->setWordWrap(true);
    auto *noteBar = new QHBoxLayout;
    noteBar->addWidget(m_note, 1);
    m_detailsButton = new QToolButton;
    m_detailsButton->setText(QStringLiteral("Диагностика"));
    m_detailsButton->setCheckable(true);
    noteBar->addWidget(m_detailsButton);
    layout->addLayout(noteBar);
    m_details = new QTextBrowser;
    m_details->setMaximumHeight(120);
    m_details->hide();
    connect(m_detailsButton, &QToolButton::toggled, m_details, &QWidget::setVisible);
    layout->addWidget(m_details);
    auto *bottom = new QHBoxLayout;
    m_progress = new QProgressBar;
    m_progress->setMaximumWidth(150);
    bottom->addWidget(m_progress);
    m_status = new QLabel(QStringLiteral("Сведения ещё не запрашивались"));
    m_status->setTextFormat(Qt::PlainText);
    m_status->setWordWrap(true);
    bottom->addWidget(m_status, 1);
    m_refresh = new QPushButton(QStringLiteral("Обновить"));
    connect(m_refresh, &QPushButton::clicked, this, [this] { busy() ? stopFetch() : startFetch(); });
    bottom->addWidget(m_refresh);
    m_save = new QPushButton(QStringLiteral("Сохранить отчёт…"));
    m_save->setIcon(icons::icon(QStringLiteral("menu_save")));
    connect(m_save, &QPushButton::clicked, this, &DeviceInfoDialog::saveReport);
    bottom->addWidget(m_save);
    auto *close = new QPushButton(QStringLiteral("Закрыть"));
    connect(close, &QPushButton::clicked, this, &QDialog::reject);
    bottom->addWidget(close);
    layout->addLayout(bottom);
    const QList<QPair<QString, std::function<void()>>> shortcuts{
        {QStringLiteral("F5"), [this] { startFetch(); }},
        {QStringLiteral("Ctrl+F"), [this] { m_search->setFocus(); }},
        {QStringLiteral("Ctrl+C"), [this] { copySelection(); }},
        {QStringLiteral("Ctrl+S"), [this] { saveReport(); }},
    };
    for (const auto &[key, action] : shortcuts)
        connect(new QShortcut(QKeySequence(key), this), &QShortcut::activated, this, action);
    setTabOrder(m_tree, m_table);
    setTabOrder(m_table, m_search);
}

void DeviceInfoDialog::populateTree(const QJsonObject &catalog)
{
    m_tree->clear();
    m_categoryItems.clear();
    auto *summary = new QTreeWidgetItem(m_tree, {QStringLiteral("Сводка")});
    summary->setData(0, Qt::UserRole, SummaryKey);
    const QJsonObject iconKeys = catalog.value(QStringLiteral("icons")).toObject();
    for (const QJsonValue &value : catalog.value(QStringLiteral("groups")).toArray()) {
        const QJsonArray group = value.toArray();
        const QString name = group.at(0).toString();
        auto *parent = new QTreeWidgetItem(m_tree, {name});
        parent->setData(0, Qt::UserRole, GroupPrefix + name);
        parent->setToolTip(0, name);
        for (const QJsonValue &child : group.at(1).toArray()) {
            auto *item = new QTreeWidgetItem(parent, {child.toString()});
            item->setData(0, Qt::UserRole, child.toString());
            item->setIcon(0, icons::icon(iconKeys.value(child.toString()).toString()));
            item->setToolTip(0, child.toString());
            m_categoryItems.insert(child.toString(), item);
        }
    }
    m_tree->expandAll();
    m_tree->setCurrentItem(summary);
}

QString DeviceInfoDialog::currentKey() const
{
    const QTreeWidgetItem *item = m_tree->currentItem();
    return item ? item->data(0, Qt::UserRole).toString() : SummaryKey;
}

void DeviceInfoDialog::selectKey(const QString &key)
{
    QTreeWidgetItemIterator it(m_tree);
    while (*it) {
        if ((*it)->data(0, Qt::UserRole).toString() == key) {
            m_tree->setCurrentItem(*it);
            return;
        }
        ++it;
    }
}

void DeviceInfoDialog::start(const QString &profile, const QStringList &names)
{
    if (busy() || !m_loaded)
        return;
    m_startTimer->stop();
    m_previousAction->setChecked(false);
    m_previous = m_snapshot;
    m_cancelling = false;
    m_requestId = QStringLiteral("pending");
    QJsonObject body{{QStringLiteral("profile"), profile}};
    if (!names.isEmpty())
        body.insert(QStringLiteral("names"), QJsonArray::fromStringList(names));
    render();
    m_connection->request("POST", QStringLiteral("/hosts/%1/device-info").arg(m_iid), body, {}, this, [this](const ApiResult &result) {
        if (!result.ok) {
            m_requestId.clear();
            m_status->setText(result.status == 404 ? QStringLiteral("Устройство удалено или изменено; откройте карточку заново")
                                                   : result.message);
            render();
            return;
        }
        m_requestId = result.object().value(QStringLiteral("request_id")).toString();
        m_snapshot = result.object().value(QStringLiteral("snapshot")).toObject();
        m_lastRender.clear();
        render();
        // События, пришедшие раньше ответа (сбор уже идёт в ядре).
        const auto early = std::exchange(m_earlyEvents, {});
        for (const auto &[type, data] : early)
            handleEvent(type, data);
    });
}

void DeviceInfoDialog::startFetch()
{
    start(QStringLiteral("full"), strings(m_catalog.value(QStringLiteral("full"))));
}

void DeviceInfoDialog::refreshCategory()
{
    const QString key = currentKey();
    if (m_categoryItems.contains(key))
        start(QStringLiteral("section"), {key});
}

void DeviceInfoDialog::stopFetch()
{
    m_startTimer->stop();
    if (!busy() || m_requestId == QLatin1String("pending"))
        return;
    m_cancelling = true;
    m_snapshot.insert(QStringLiteral("status"), QStringLiteral("cancelling"));
    m_connection->request("POST", QStringLiteral("/device-info/%1/release").arg(m_requestId), QJsonObject(), {}, this,
                          [](const ApiResult &) {});
    render();
}

void DeviceInfoDialog::handleEvent(const QString &type, const QJsonObject &data)
{
    if (m_requestId == QLatin1String("pending")) {
        if (data.value(QStringLiteral("iid")).toString() == m_iid)
            m_earlyEvents.append({type, data});
        return;
    }
    if (!busy() || data.value(QStringLiteral("request_id")).toString() != m_requestId)
        return;
    if (type == QLatin1String("device_info.progress")) {
        const int done = data.value(QStringLiteral("done")).toInt();
        const int total = data.value(QStringLiteral("total")).toInt();
        if (!m_cancelling)
            m_snapshot.insert(QStringLiteral("status"), done ? QStringLiteral("collecting") : QStringLiteral("connecting"));
        m_progress->setRange(0, total);
        m_progress->setValue(qMin(done, qMax(0, total - 1)));
        m_status->setText(QStringLiteral("%1 (%2/%3)").arg(data.value(QStringLiteral("message")).toString()).arg(done).arg(total));
    } else if (type == QLatin1String("device_info.category")) {
        QJsonObject categories = m_snapshot.value(QStringLiteral("categories")).toObject();
        categories.insert(data.value(QStringLiteral("name")).toString(), data.value(QStringLiteral("category")).toObject());
        m_snapshot.insert(QStringLiteral("categories"), categories);
        scheduleRender();
    } else if (type == QLatin1String("device_info.finished")) {
        m_snapshot = data.value(QStringLiteral("snapshot")).toObject();
        m_requestId.clear();
        m_cancelling = false;
        m_lastRender.clear();
        render();
        emit fetched();
    }
}

void DeviceInfoDialog::scheduleRender()
{
    if (!m_renderTimer->isActive())
        m_renderTimer->start();
}

QJsonObject DeviceInfoDialog::displaySnapshot() const
{
    return m_previousAction->isChecked() ? m_previous : m_snapshot;
}

QString DeviceInfoDialog::ownerName() const
{
    // Хост удалённой ноды собирает нода: владелец - её имя.
    const QString node = m_host.value(QStringLiteral("node_name")).toString();
    return node.isEmpty() ? QStringLiteral("Локальный экземпляр") : node;
}

QJsonArray DeviceInfoDialog::summaryRows(const QJsonObject &snapshot) const
{
    QJsonArray rows;
    const bool has = !snapshot.isEmpty();
    rows << pair(QStringLiteral("Имя устройства"), m_host.value(QStringLiteral("name")).toString())
         << pair(QStringLiteral("Хост"), m_host.value(QStringLiteral("host")).toString())
         << pair(QStringLiteral("Владелец"), ownerName())
         << pair(QStringLiteral("SSH endpoint"), has ? snapshot.value(QStringLiteral("endpoint")).toString() : m_endpoint)
         << pair(QStringLiteral("Последний статус хоста"), m_online ? QStringLiteral("Онлайн") : QStringLiteral("Офлайн (можно проверить вручную)"));
    if (!has)
        return rows;
    rows << pair(QStringLiteral("Источник"), snapshot.value(QStringLiteral("transport")).toString())
         << pair(QStringLiteral("Время снимка"), snapshot.value(QStringLiteral("started_at")).toString())
         << pair(QStringLiteral("Результат"), deviceInfoStatusLabel(snapshot.value(QStringLiteral("status")).toString()))
         << pair(QStringLiteral("Проблемных разделов"), QString::number(problemCount(snapshot)));
    static const QSet<QString> wanted{QStringLiteral("Имя хоста"), QStringLiteral("Операционная система"), QStringLiteral("Ядро"),
                                      QStringLiteral("Модель процессора"), QStringLiteral("Ядра"), QStringLiteral("Потоки"),
                                      QStringLiteral("Общая память"), QStringLiteral("Доступная память")};
    const QJsonObject categories = snapshot.value(QStringLiteral("categories")).toObject();
    // Порядок разделов - порядок каталога (в JSON ключи отсортированы).
    for (const QString &name : strings(m_catalog.value(QStringLiteral("full")))) {
        const QJsonObject category = categories.value(name).toObject();
        if (strings(category.value(QStringLiteral("columns"))) != QStringList{QStringLiteral("Свойство"), QStringLiteral("Значение")})
            continue;
        for (const QJsonValue &row : category.value(QStringLiteral("rows")).toArray()) {
            const QJsonArray cells = row.toArray();
            const QString key = cells.at(0).toObject().value(QStringLiteral("display")).toString();
            if (wanted.contains(key))
                rows << pair(key, cells.at(1).toObject().value(QStringLiteral("display")).toString());
        }
    }
    for (const QString &name : {QStringLiteral("Накопители"), QStringLiteral("Сеть"), QStringLiteral("Дисковое пространство")}) {
        if (categories.contains(name)) {
            const QJsonObject category = categories.value(name).toObject();
            rows << pair(name, QStringLiteral("%1 записей; %2")
                                   .arg(category.value(QStringLiteral("rows")).toArray().size())
                                   .arg(deviceInfoStatusLabel(category.value(QStringLiteral("status")).toString())));
        }
    }
    return rows;
}

void DeviceInfoDialog::render()
{
    const QJsonObject snapshot = displaySnapshot();
    const bool isBusy = busy();
    const QJsonObject categories = snapshot.value(QStringLiteral("categories")).toObject();
    const QString status = snapshot.value(QStringLiteral("status")).toString();
    m_refresh->setText(isBusy ? QStringLiteral("Остановить") : QStringLiteral("Обновить"));
    m_refresh->setEnabled(!m_cancelling);
    m_previousAction->setEnabled(!m_previous.isEmpty());
    m_progress->setVisible(isBusy);
    if (!snapshot.isEmpty() && (!isBusy || status == QLatin1String("cancelling")))
        m_status->setText(QStringLiteral("%1; разделов %2/%3, проблемных: %4")
                              .arg(deviceInfoStatusLabel(status))
                              .arg(categories.size())
                              .arg(snapshot.value(QStringLiteral("expected_categories")).toArray().size())
                              .arg(problemCount(snapshot)));
    if (m_previousAction->isChecked() && !snapshot.isEmpty())
        m_status->setText(QStringLiteral("Устаревший снимок от %1; %2")
                              .arg(snapshot.value(QStringLiteral("started_at")).toString(), deviceInfoStatusLabel(status)));
    else if (!snapshot.isEmpty() && snapshot.value(QStringLiteral("request_id")).toString() == m_cacheRequestId && !isBusy)
        m_status->setText(QStringLiteral("Кэш от %1 (%2); %3")
                              .arg(snapshot.value(QStringLiteral("started_at")).toString(),
                                   m_cacheFresh ? QStringLiteral("свежий") : QStringLiteral("устарел"), deviceInfoStatusLabel(status)));

    const QString key = currentKey();
    const QString query = m_search->text();
    auto matches = [&query](const QString &text) { return text.contains(query, Qt::CaseInsensitive); };
    for (auto it = m_categoryItems.cbegin(); it != m_categoryItems.cend(); ++it) {
        const QString &name = it.key();
        const bool present = categories.contains(name);
        const QJsonObject category = categories.value(name).toObject();
        const QString categoryStatus = present ? deviceInfoStatusLabel(category.value(QStringLiteral("status")).toString())
                                               : QStringLiteral("Не запрашивалось");
        const QJsonArray rows = category.value(QStringLiteral("rows")).toArray();
        QString label = name;
        if (!present || category.value(QStringLiteral("status")).toString() != QLatin1String("complete"))
            label += QStringLiteral(" - ") + categoryStatus;
        it.value()->setText(0, label);
        it.value()->setToolTip(0, QStringLiteral("%1\n%2\n%3").arg(name, categoryStatus, category.value(QStringLiteral("diagnostic")).toString()));
        bool match = query.isEmpty() || matches(name);
        for (int r = 0; !match && r < rows.size(); ++r) {
            for (const QJsonValue &value : rows.at(r).toArray()) {
                if (matches(value.toObject().value(QStringLiteral("display")).toString())) {
                    match = true;
                    break;
                }
            }
        }
        it.value()->setHidden(m_everywhere->isChecked() && !match);
    }
    for (int i = 1; i < m_tree->topLevelItemCount(); ++i) {
        QTreeWidgetItem *group = m_tree->topLevelItem(i);
        bool allHidden = true;
        for (int j = 0; j < group->childCount(); ++j)
            allHidden = allHidden && group->child(j)->isHidden();
        group->setHidden(allHidden);
    }

    QStringList columns{QStringLiteral("Свойство"), QStringLiteral("Значение")};
    QJsonArray rows;
    QString note;
    const QJsonObject category = categories.value(key).toObject();
    if (!query.isEmpty() && m_everywhere->isChecked() && !snapshot.isEmpty()) {
        columns = {QStringLiteral("Раздел"), QStringLiteral("Свойство / строка"), QStringLiteral("Значение")};
        for (const QString &name : strings(m_catalog.value(QStringLiteral("full")))) {
            for (const QJsonValue &value : categories.value(name).toObject().value(QStringLiteral("rows")).toArray()) {
                const QJsonArray cells = value.toArray();
                bool hit = matches(name);
                QStringList rest;
                for (int c = 0; c < cells.size(); ++c) {
                    const QString text = cells.at(c).toObject().value(QStringLiteral("display")).toString();
                    hit = hit || matches(text);
                    if (c > 0)
                        rest << text;
                }
                if (hit)
                    rows << QJsonArray{cell(name), cells.at(0), QJsonObject{{QStringLiteral("display"), rest.join(QStringLiteral(" | "))},
                                                                         {QStringLiteral("value"), QJsonValue()}}};
            }
        }
        note = QStringLiteral("Поиск по всем полученным разделам; сетевые запросы не выполняются");
    } else if (key == SummaryKey) {
        rows = summaryRows(snapshot);
        note = !snapshot.isEmpty() ? snapshot.value(QStringLiteral("diagnostic")).toString()
                                   : QStringLiteral("Нажмите «Обновить» для проверки хоста");
    } else if (categories.contains(key)) {
        columns = strings(category.value(QStringLiteral("columns")));
        rows = category.value(QStringLiteral("rows")).toArray();
        note = QStringLiteral("%1; источник: %2; %3. %4")
                   .arg(deviceInfoStatusLabel(category.value(QStringLiteral("status")).toString()),
                        snapshot.value(QStringLiteral("owner")).toString(), category.value(QStringLiteral("timestamp")).toString(),
                        category.value(QStringLiteral("diagnostic")).toString());
    } else if (key.startsWith(GroupPrefix)) {
        const QString group = key.mid(GroupPrefix.size());
        for (const QJsonValue &value : m_catalog.value(QStringLiteral("groups")).toArray()) {
            if (value.toArray().at(0).toString() != group)
                continue;
            for (const QJsonValue &name : value.toArray().at(1).toArray()) {
                const QString state = categories.contains(name.toString())
                                          ? deviceInfoStatusLabel(categories.value(name.toString()).toObject().value(QStringLiteral("status")).toString())
                                          : QStringLiteral("Не запрашивалось");
                rows << QJsonArray{QJsonObject{{QStringLiteral("display"), name.toString()}, {QStringLiteral("value"), QJsonValue()}},
                                   QJsonObject{{QStringLiteral("display"), state}, {QStringLiteral("value"), QJsonValue()}}};
            }
        }
        note = QStringLiteral("Выберите раздел стрелками или мышью");
    } else {
        const QStringList known = strings(m_catalog.value(QStringLiteral("columns")).toObject().value(key));
        if (!known.isEmpty())
            columns = known;
        note = isBusy ? QStringLiteral("Ожидание сбора раздела…")
                      : QStringLiteral("Данные раздела не получены. Нажмите «Обновить» для повторного сбора.");
    }
    const QString renderKey = QString::fromUtf8(QJsonDocument(QJsonArray{key, QJsonArray::fromStringList(columns), rows, query,
                                                                         m_everywhere->isChecked()})
                                                    .toJson(QJsonDocument::Compact));
    if (renderKey != m_lastRender) {
        const QString oldKey = m_shownKey;
        QHeaderView *header = m_table->horizontalHeader();
        if (!oldKey.isEmpty())
            m_sorts.insert(oldKey, {header->sortIndicatorSection(), header->sortIndicatorOrder()});
        QSet<QPair<QString, int>> selected;
        for (const QModelIndex &index : m_table->selectionModel()->selectedIndexes())
            selected.insert({m_proxy->index(index.row(), 0).data().toString(), index.column()});
        const int scroll = m_table->verticalScrollBar()->value();
        m_table->setSortingEnabled(false);
        m_proxy->sort(-1);
        m_model->setQuery(query);
        m_model->setRows(columns, rows);
        m_proxy->setFilterFixedString(m_everywhere->isChecked() ? QString() : query);
        if (key != SummaryKey) {
            m_table->setSortingEnabled(true);
            const auto [column, order] = m_sorts.value(key, {0, Qt::AscendingOrder});
            m_table->sortByColumn(qMin(column, int(columns.size()) - 1), order);
        }
        if (oldKey == key) {
            for (int row = 0; row < m_proxy->rowCount() && !selected.isEmpty(); ++row) {
                const QString first = m_proxy->index(row, 0).data().toString();
                for (int column = 0; column < m_proxy->columnCount(); ++column) {
                    if (selected.contains({first, column}))
                        m_table->selectionModel()->select(m_proxy->index(row, column), QItemSelectionModel::Select);
                }
            }
            m_table->verticalScrollBar()->setValue(scroll);
        }
        m_shownKey = key;
        m_lastRender = renderKey;
        m_fitTimer->start(0);
    }
    m_note->setText(note);
    if (!snapshot.isEmpty()) {
        QStringList lines{snapshot.value(QStringLiteral("diagnostic")).toString(),
                          QStringLiteral("Запрос: %1").arg(snapshot.value(QStringLiteral("request_id")).toString()),
                          QStringLiteral("Метрики: %1").arg(QString::fromUtf8(QJsonDocument(snapshot.value(QStringLiteral("metrics")).toObject())
                                                                                .toJson(QJsonDocument::Compact)))};
        for (auto it = categories.begin(); it != categories.end(); ++it) {
            const QString diagnostic = it.value().toObject().value(QStringLiteral("diagnostic")).toString();
            if (!diagnostic.isEmpty())
                lines << QStringLiteral("%1: %2").arg(it.key(), diagnostic);
        }
        m_details->setPlainText(lines.join(QLatin1Char('\n')));
    }
}

bool DeviceInfoDialog::eventFilter(QObject *watched, QEvent *event)
{
    if (watched == m_table->viewport() && event->type() == QEvent::Resize) {
        auto *resize = static_cast<QResizeEvent *>(event);
        if (resize->size().width() != resize->oldSize().width())
            m_fitTimer->start(0);
    }
    return QDialog::eventFilter(watched, event);
}

void DeviceInfoDialog::fitColumns()
{
    // По содержимому, но длинные поля не шире доли видимой области.
    QHeaderView *header = m_table->horizontalHeader();
    header->setStretchLastSection(false);
    header->setSectionResizeMode(QHeaderView::Interactive);
    header->setResizeContentsPrecision(200);
    m_table->resizeColumnsToContents();
    const int available = qMax(1, m_table->viewport()->width());
    for (int column = 0; column < m_proxy->columnCount(); ++column) {
        const int maximum = qMax(120, int(available * (column == 0 ? 0.45 : 0.65)));
        if (header->sectionSize(column) > maximum)
            header->resizeSection(column, maximum);
    }
    header->setStretchLastSection(true);
}

void DeviceInfoDialog::showTreeMenu(const QPoint &pos)
{
    if (QTreeWidgetItem *item = m_tree->itemAt(pos))
        m_tree->setCurrentItem(item);
    QMenu menu(this);
    QAction *refresh = menu.addAction(QStringLiteral("Обновить раздел"), this, &DeviceInfoDialog::refreshCategory);
    refresh->setEnabled(!busy() && m_categoryItems.contains(currentKey()));
    menu.addAction(QStringLiteral("Сравнить снимки…"), this, &DeviceInfoDialog::compare);
    menu.addAction(m_previousAction);
    menu.exec(m_tree->viewport()->mapToGlobal(pos));
}

void DeviceInfoDialog::showCopyMenu(const QPoint &pos)
{
    QMenu menu(this);
    menu.addAction(QStringLiteral("Копировать выделенные ячейки"), this, &DeviceInfoDialog::copySelection);
    menu.addAction(QStringLiteral("Копировать строки"), this, [this] { copyTableRows(false); });
    menu.addAction(QStringLiteral("Копировать раздел"), this, [this] { copyTableRows(true); });
    menu.exec(m_table->viewport()->mapToGlobal(pos));
}

void DeviceInfoDialog::copyRows(const QList<QStringList> &rows)
{
    QString text;
    for (const QStringList &row : rows) {
        QStringList fields;
        for (const QString &value : row)
            fields << tsvField(value);
        text += fields.join(QLatin1Char('\t')) + QStringLiteral("\r\n");
    }
    QApplication::clipboard()->setText(text);
}

void DeviceInfoDialog::copySelection()
{
    QModelIndexList indexes = m_table->selectionModel()->selectedIndexes();
    if (indexes.isEmpty())
        return;
    std::sort(indexes.begin(), indexes.end(), [](const QModelIndex &a, const QModelIndex &b) {
        return a.row() != b.row() ? a.row() < b.row() : a.column() < b.column();
    });
    QList<QStringList> rows;
    int last = -1;
    for (const QModelIndex &index : std::as_const(indexes)) {
        if (index.row() != last) {
            rows.append(QStringList());
            last = index.row();
        }
        rows.last() << index.data().toString();
    }
    copyRows(rows);
}

void DeviceInfoDialog::copyTableRows(bool all)
{
    QList<int> rowNumbers;
    if (all) {
        for (int row = 0; row < m_proxy->rowCount(); ++row)
            rowNumbers << row;
    } else {
        QSet<int> unique;
        for (const QModelIndex &index : m_table->selectionModel()->selectedIndexes())
            unique.insert(index.row());
        rowNumbers = QList<int>(unique.begin(), unique.end());
        std::sort(rowNumbers.begin(), rowNumbers.end());
    }
    QList<QStringList> rows;
    for (int row : std::as_const(rowNumbers)) {
        QStringList values;
        for (int column = 0; column < m_proxy->columnCount(); ++column)
            values << m_proxy->index(row, column).data().toString();
        rows << values;
    }
    copyRows(rows);
}

void DeviceInfoDialog::saveReport()
{
    QJsonObject snapshot = displaySnapshot();
    if (snapshot.isEmpty())
        snapshot = {{QStringLiteral("name"), m_host.value(QStringLiteral("name"))}, {QStringLiteral("host"), m_host.value(QStringLiteral("host"))},
                    {QStringLiteral("owner"), ownerName()}, {QStringLiteral("transport"), QStringLiteral("ssh")},
                    {QStringLiteral("endpoint"), m_endpoint}, {QStringLiteral("status"), QStringLiteral("idle")}};
    const QString key = currentKey();
    const QJsonObject categories = snapshot.value(QStringLiteral("categories")).toObject();
    QMenu scope(this);
    QAction *allAction = scope.addAction(QStringLiteral("Все полученные разделы (включая персональные и сетевые сведения)"));
    QAction *currentAction = scope.addAction(QStringLiteral("Текущий раздел"));
    currentAction->setEnabled(categories.contains(key));
    scope.addAction(QStringLiteral("Видимые разделы"));
    QAction *selected = scope.exec(m_save->mapToGlobal(m_save->rect().bottomLeft()));
    if (!selected)
        return;
    QJsonValue names;
    int count = -1;
    if (selected == currentAction) {
        names = QJsonArray{key};
        count = 1;
    } else if (selected != allAction) {
        QJsonArray visible;
        for (auto it = m_categoryItems.cbegin(); it != m_categoryItems.cend(); ++it)
            if (!it.value()->isHidden())
                visible << it.key();
        count = int(visible.size());
        names = visible;
    }
    QString formats = QStringLiteral("Текст (*.txt);;JSON (*.json)");
    if (count == 1)
        formats += QStringLiteral(";;CSV (*.csv);;TSV (*.tsv)");
    const QString path = QFileDialog::getSaveFileName(
        this, QStringLiteral("Сохранить отчёт"),
        QStringLiteral("device_info_%1.txt").arg(QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_HHmmss"))), formats);
    if (path.isEmpty())
        return;
    const QString suffix = path.section(QLatin1Char('.'), -1).toLower();
    const QString format = QStringList{QStringLiteral("txt"), QStringLiteral("json"), QStringLiteral("csv"), QStringLiteral("tsv")}.contains(suffix)
                               ? suffix
                               : QStringLiteral("txt");
    QJsonObject body{{QStringLiteral("snapshot"), snapshot}, {QStringLiteral("format"), format}, {QStringLiteral("path"), path}};
    if (!names.isNull())
        body.insert(QStringLiteral("names"), names);
    m_connection->request("POST", QStringLiteral("/device-info/report"), body, {}, this, [this, path](const ApiResult &result) {
        if (result.ok)
            m_status->setText(QStringLiteral("Отчёт сохранён: %1").arg(path));
        else
            QMessageBox::critical(this, QStringLiteral("Ошибка"), result.message);
    });
}

void DeviceInfoDialog::compare()
{
    const QJsonObject current = displaySnapshot();
    if (current.isEmpty())
        return;
    m_connection->get(QStringLiteral("/device-info/snapshots"), this, [this, current](const ApiResult &result) {
        QList<QJsonObject> candidates;
        if (!m_previous.isEmpty())
            candidates << m_previous;
        for (const QJsonValue &value : result.object().value(QStringLiteral("snapshots")).toArray())
            candidates << value.toObject();
        QList<QJsonObject> unique;
        QSet<QString> seen{current.value(QStringLiteral("request_id")).toString()};
        for (const QJsonObject &item : std::as_const(candidates)) {
            const QString id = item.value(QStringLiteral("request_id")).toString();
            if (!seen.contains(id)) {
                seen.insert(id);
                unique << item;
            }
        }
        if (unique.isEmpty()) {
            QMessageBox::information(this, QStringLiteral("Сравнение"),
                                     QStringLiteral("Откройте другое устройство или обновите текущий снимок для сравнения с предыдущим."));
            return;
        }
        QStringList labels;
        for (const QJsonObject &item : std::as_const(unique))
            labels << QStringLiteral("%1 - %2 - %3 - %4 (%5)")
                          .arg(item.value(QStringLiteral("name")).toString(), item.value(QStringLiteral("owner")).toString(),
                               item.value(QStringLiteral("started_at")).toString(),
                               deviceInfoStatusLabel(item.value(QStringLiteral("status")).toString()),
                               item.value(QStringLiteral("request_id")).toString().left(8));
        bool accepted = false;
        const QString chosen = QInputDialog::getItem(this, QStringLiteral("Сравнить снимки"), QStringLiteral("С чем сравнить текущий снимок:"),
                                                     labels, 0, false, &accepted);
        if (!accepted)
            return;
        const QJsonObject previous = unique.at(int(labels.indexOf(chosen)));
        m_connection->request("POST", QStringLiteral("/device-info/compare"),
                              QJsonObject{{QStringLiteral("previous"), previous}, {QStringLiteral("current"), current}}, {}, this,
                              [this, previous, current](const ApiResult &compared) {
            if (!compared.ok)
                return;
            auto *dialog = new QDialog(this);
            dialog->setAttribute(Qt::WA_DeleteOnClose);
            dialog->setWindowTitle(QStringLiteral("Сравнение снимков информации об устройстве"));
            dialog->setSizeGripEnabled(true);
            auto *layout = new QVBoxLayout(dialog);
            auto describe = [](const QJsonObject &item) {
                return QStringLiteral("%1, %2, %3, %4")
                    .arg(item.value(QStringLiteral("name")).toString(), item.value(QStringLiteral("owner")).toString(),
                         item.value(QStringLiteral("started_at")).toString(),
                         deviceInfoStatusLabel(item.value(QStringLiteral("status")).toString()));
            };
            auto *note = new QLabel(QStringLiteral("Раньше: %1\nСейчас: %2").arg(describe(previous), describe(current)));
            note->setTextFormat(Qt::PlainText);
            note->setWordWrap(true);
            layout->addWidget(note);
            auto *table = new QTableView(dialog);
            auto *model = new DeviceInfoTableModel(table);
            QJsonArray rows;
            for (const QJsonValue &row : compared.object().value(QStringLiteral("rows")).toArray()) {
                QJsonArray cells;
                for (const QJsonValue &value : row.toArray())
                    cells << cell(value.toString());
                rows << cells;
            }
            model->setRows({QStringLiteral("Раздел"), QStringLiteral("Поле / строка"), QStringLiteral("Раньше"), QStringLiteral("Сейчас"),
                            QStringLiteral("Изменение")},
                           rows);
            auto *proxy = new DeviceInfoFilter(table);
            proxy->setSourceModel(model);
            table->setModel(proxy);
            table->setSortingEnabled(true);
            table->setEditTriggers(QAbstractItemView::NoEditTriggers);
            table->horizontalHeader()->setStretchLastSection(true);
            layout->addWidget(table);
            if (rows.isEmpty())
                layout->addWidget(new QLabel(QStringLiteral("Различий в полученных данных нет")));
            auto *button = new QPushButton(QStringLiteral("Закрыть"), dialog);
            connect(button, &QPushButton::clicked, dialog, &QDialog::close);
            layout->addWidget(button);
            const QRect available = screen()->availableGeometry();
            dialog->resize(qMin(1000, available.width() - 20), qMin(600, available.height() - 40));
            dialog->show();
        });
    });
}

void DeviceInfoDialog::restoreGeometryState()
{
    ViewState state;
    const QRect available = screen()->availableGeometry();
    setMinimumSize(qMin(640, available.width()), qMin(420, available.height()));
    resize(qMin(1100, available.width() - 20), qMin(700, available.height() - 40));
    const QString geometry = state.get(QStringLiteral("device_info"), QStringLiteral("geometry")).toString();
    if (!geometry.isEmpty())
        restoreGeometry(QByteArray::fromBase64(geometry.toLatin1()));
    resize(qMin(width(), available.width()), qMin(height(), available.height()));
    QRect rect = frameGeometry();
    if (!available.contains(rect)) {
        rect.moveCenter(available.center());
        move(rect.topLeft());
    }
    QList<int> sizes;
    for (const QVariant &value : state.get(QStringLiteral("device_info"), QStringLiteral("splitter")).toList())
        sizes << value.toInt();
    m_splitter->setSizes(sizes.size() == 2 ? sizes : QList<int>{240, 760});
}

void DeviceInfoDialog::saveGeometryState()
{
    ViewState state;
    state.set(QStringLiteral("device_info"), QStringLiteral("geometry"), QString::fromLatin1(saveGeometry().toBase64()));
    QVariantList sizes;
    for (int size : m_splitter->sizes())
        sizes << size;
    state.set(QStringLiteral("device_info"), QStringLiteral("splitter"), sizes);
}

void DeviceInfoDialog::done(int result)
{
    // Сбор отменяет ядро, когда от него отказались все окна; окно закрывается сразу.
    m_startTimer->stop();
    m_renderTimer->stop();
    m_fitTimer->stop();
    if (busy() && m_requestId != QLatin1String("pending"))
        m_connection->request("POST", QStringLiteral("/device-info/%1/release").arg(m_requestId), QJsonObject(), {}, m_connection,
                              [](const ApiResult &) {});
    m_requestId.clear();
    saveGeometryState();
    QDialog::done(result);
    deleteLater();
}

} // namespace dno
