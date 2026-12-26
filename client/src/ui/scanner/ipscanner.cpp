#include "ui/scanner/ipscanner.h"
#include "ui/common/clientsettings.h"

#include "core/coreconnection.h"
#include "ui/common/checkablecombo.h"
#include "ui/common/credentialselector.h"
#include "ui/settings/configwidgets.h"
#include "ui/common/flowlayout.h"
#include "ui/common/icons.h"
#include "ui/common/motiontracker.h"

#include <QButtonGroup>
#include <QCheckBox>
#include <QCloseEvent>
#include <QComboBox>
#include <QFileDialog>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QProgressBar>
#include <QPushButton>
#include <QRadioButton>
#include <QSaveFile>
#include <QSlider>
#include <QSpinBox>
#include <QStandardItemModel>
#include <QStyledItemDelegate>
#include <QTableWidget>
#include <QToolButton>
#include <QVBoxLayout>

#include <algorithm>
#include <optional>

namespace dno {

namespace {

constexpr const char *FolderKind = "folder";
constexpr const char *HostKind = "host";

QString sortKey(const QString &value)
{
    return value.toCaseFolded();
}

// Строгий разбор IPv4: четыре десятичных октета 0..255 без ведущих нулей.
std::optional<quint32> parseIpv4(const QString &text)
{
    const QStringList parts = text.split(QLatin1Char('.'));
    if (parts.size() != 4)
        return std::nullopt;
    quint32 value = 0;
    for (const QString &part : parts) {
        if (part.isEmpty() || part.size() > 3)
            return std::nullopt;
        for (const QChar ch : part)
            if (ch < QLatin1Char('0') || ch > QLatin1Char('9'))
                return std::nullopt;
        if (part.size() > 1 && part.startsWith(QLatin1Char('0')))
            return std::nullopt;
        const int octet = part.toInt();
        if (octet > 255)
            return std::nullopt;
        value = (value << 8) | static_cast<quint32>(octet);
    }
    return value;
}

// Длина префикса маски (сетевой 255.255.255.0 или обратной 0.0.0.255); иначе nullopt.
std::optional<int> maskPrefix(quint32 mask)
{
    const auto contiguous = [](quint32 bits) -> std::optional<int> {
        int ones = 0;
        while (ones < 32 && (bits & (0x80000000u >> ones)))
            ++ones;
        const quint32 expected = ones == 0 ? 0 : 0xFFFFFFFFu << (32 - ones);
        return bits == expected ? std::optional<int>(ones) : std::nullopt;
    };
    if (const std::optional<int> prefix = contiguous(mask))
        return prefix;
    // Обратная маска: нули слева, единицы справа.
    if (const std::optional<int> inverted = contiguous(~mask))
        return inverted;
    return std::nullopt;
}

// Сеть IPv4 в записи «адрес», «адрес/префикс» или «адрес/маска»: длина префикса.
std::optional<int> parseIpv4Network(const QString &text)
{
    const qsizetype slash = text.indexOf(QLatin1Char('/'));
    if (slash < 0)
        return parseIpv4(text) ? std::optional<int>(32) : std::nullopt;
    if (!parseIpv4(text.left(slash)))
        return std::nullopt;
    const QString suffix = text.mid(slash + 1);
    bool digits = !suffix.isEmpty();
    for (const QChar ch : suffix)
        digits = digits && ch >= QLatin1Char('0') && ch <= QLatin1Char('9');
    if (digits) {
        bool ok = false;
        const int prefix = suffix.toInt(&ok);
        return ok && prefix <= 32 ? std::optional<int>(prefix) : std::nullopt;
    }
    if (const std::optional<quint32> mask = parseIpv4(suffix))
        return maskPrefix(*mask);
    return std::nullopt;
}

QString ipv4Text(quint32 value)
{
    return QStringLiteral("%1.%2.%3.%4").arg(value >> 24).arg((value >> 16) & 0xff).arg((value >> 8) & 0xff).arg(value & 0xff);
}

QString portsText(const QStringList &ports)
{
    if (ports == QStringList{QStringLiteral("icmp")})
        return QStringLiteral("ICMP");
    return ports.join(QStringLiteral(", "));
}

QString probeLabel(const QString &state)
{
    static const QHash<QString, QString> labels{
        {QStringLiteral("open"), QStringLiteral("ответил")},
        {QStringLiteral("closed"), QStringLiteral("закрыт")},
        {QStringLiteral("timeout"), QStringLiteral("таймаут (нет ответа)")},
        {QStringLiteral("unreachable"), QStringLiteral("сеть/хост недоступны")},
        {QStringLiteral("error"), QStringLiteral("ошибка проверки")},
        {QStringLiteral("no_reply"), QStringLiteral("нет Echo Reply")},
        {QStringLiteral("cancelled"), QStringLiteral("отменено")},
        {QStringLiteral("invalid"), QStringLiteral("неподтверждённый ответ")},
    };
    return labels.value(state, state);
}

// Поле CSV с разделителем «;»: кавычки только при необходимости.
QString csvField(const QString &value)
{
    if (value.contains(QLatin1Char(';')) || value.contains(QLatin1Char('"')) || value.contains(QLatin1Char('\n')) ||
        value.contains(QLatin1Char('\r'))) {
        QString escaped = value;
        escaped.replace(QLatin1Char('"'), QStringLiteral("\"\""));
        return QLatin1Char('"') + escaped + QLatin1Char('"');
    }
    return value;
}

bool isFolderItem(const QStandardItem *item)
{
    return item && item->data(IPScannerTree::KindRole).toString() == QLatin1String(FolderKind);
}

bool isHostItem(const QStandardItem *item)
{
    return item && item->data(IPScannerTree::KindRole).toString() == QLatin1String(HostKind);
}

QStandardItem *makeTreeItem(const QString &text, bool folder)
{
    auto *item = new QStandardItem(text);
    item->setData(QLatin1String(folder ? FolderKind : HostKind), IPScannerTree::KindRole);
    item->setCheckable(true);
    item->setCheckState(Qt::Unchecked);
    item->setData(static_cast<int>(Qt::Unchecked), IPScannerTree::LastCheckRole);
    item->setEditable(false);
    item->setIcon(icons::icon(folder ? QStringLiteral("folder") : QStringLiteral("offline")));
    return item;
}

QStandardItem *makeCell(const QString &text)
{
    auto *item = new QStandardItem(text);
    item->setEditable(false);
    return item;
}

// Номер порта в таблице редактора: поле 1..65535.
class PortNumberDelegate : public QStyledItemDelegate
{
public:
    using QStyledItemDelegate::QStyledItemDelegate;

    QWidget *createEditor(QWidget *parent, const QStyleOptionViewItem &, const QModelIndex &) const override
    {
        auto *editor = new QSpinBox(parent);
        editor->setRange(1, 65535);
        return editor;
    }
    void setEditorData(QWidget *editor, const QModelIndex &index) const override
    {
        bool ok = false;
        const int value = index.data().toString().trimmed().toInt(&ok);
        static_cast<QSpinBox *>(editor)->setValue(ok ? value : 1);
    }
    void setModelData(QWidget *editor, QAbstractItemModel *model, const QModelIndex &index) const override
    {
        auto *spin = static_cast<QSpinBox *>(editor);
        spin->interpretText();
        model->setData(index, QString::number(spin->value()), Qt::EditRole);
    }
};

QWidget *centeredCheck(bool checked)
{
    auto *check = new QCheckBox;
    check->setChecked(checked);
    auto *cell = new QWidget;
    auto *layout = new QVBoxLayout(cell);
    layout->addWidget(check);
    layout->setAlignment(Qt::AlignCenter);
    layout->setContentsMargins(0, 0, 0, 0);
    return cell;
}

} // namespace

// --- Ключи и подсети -------------------------------------------------------------------------

QString scannerZeroPadIp(const QString &ip)
{
    QStringList parts;
    for (const QString &part : ip.split(QLatin1Char('.'))) {
        bool ok = false;
        const int value = part.trimmed().toInt(&ok);
        if (!ok)
            return ip.toCaseFolded();
        parts.append(QStringLiteral("%1").arg(value, 3, 10, QLatin1Char('0')));
    }
    return parts.join(QLatin1Char('.'));
}

QString scannerPortsSortKey(const QString &portsText)
{
    const QString text = portsText.trimmed();
    if (text.isEmpty())
        return QStringLiteral("1");
    if (text == QLatin1String("ICMP"))
        return QStringLiteral("2");
    QList<int> ports;
    for (const QString &part : text.split(QLatin1Char(','))) {
        bool ok = false;
        const int value = part.trimmed().toInt(&ok);
        if (!ok)
            return QStringLiteral("1") + text.toCaseFolded();
        ports.append(value);
    }
    std::sort(ports.begin(), ports.end());
    QStringList keys;
    for (const int port : ports)
        keys.append(QStringLiteral("%1").arg(port, 5, 10, QLatin1Char('0')));
    return QStringLiteral("0") + keys.join(QLatin1Char(','));
}

QString scannerSubnetFor(const QString &input, const QString &ip)
{
    const QString text = input.trimmed();
    std::optional<int> network;
    if (!text.isEmpty())
        network = parseIpv4Network(text);
    // Диапазон через дефис и нераспознанный ввод - /24.
    const int prefix = network.value_or(24);
    const std::optional<quint32> address = parseIpv4(ip);
    if (!address)
        return ip.section(QLatin1Char('.'), 0, 2) + QStringLiteral(".0/24");
    if (network) {
        const quint32 mask = prefix == 0 ? 0 : 0xFFFFFFFFu << (32 - prefix);
        return QStringLiteral("%1/%2").arg(ipv4Text(*address & mask)).arg(prefix);
    }
    return ip.section(QLatin1Char('.'), 0, 2) + QStringLiteral(".0/%1").arg(prefix);
}

// --- Прокси ----------------------------------------------------------------------------------

ScannerSortProxyModel::ScannerSortProxyModel(QObject *parent) : FilterProxyModel(parent)
{
    setDynamicSortFilter(false);
    setSortRole(IPScannerTree::SortRole);
}

void ScannerSortProxyModel::setFilter(const QString &search, const QString &type)
{
    changeFilter([&] {
        searchText = search;
        deviceType = type;
    });
}

bool ScannerSortProxyModel::filterAcceptsRow(int row, const QModelIndex &parent) const
{
    if (searchText.isEmpty() && deviceType.isEmpty())
        return true;
    const QAbstractItemModel *model = sourceModel();
    const QModelIndex index = model->index(row, 0, parent);
    if (index.data(IPScannerTree::KindRole).toString() == QLatin1String(FolderKind)) {
        for (int child = 0; child < model->rowCount(index); ++child)
            if (filterAcceptsRow(child, index))
                return true;
        return false;
    }
    QStringList values;
    for (const int column : {0, 1, 3, 6})
        values.append(model->index(row, column, parent).data().toString()); // колонки «Поток» (6) может не быть
    const QString kind = model->index(row, 4, parent).data().toString();
    return (searchText.isEmpty() || values.join(QLatin1Char(' ')).toCaseFolded().contains(searchText)) &&
           (deviceType.isEmpty() || kind == deviceType);
}

// --- Итог хоста ------------------------------------------------------------------------------

ScanHostResult ScanHostResult::fromJson(const QJsonObject &item)
{
    ScanHostResult result;
    result.host = item.value(QStringLiteral("host")).toString();
    result.hostname = item.value(QStringLiteral("hostname")).toString();
    result.online = item.value(QStringLiteral("online")).toBool();
    for (const QJsonValue &port : item.value(QStringLiteral("ports")).toArray())
        result.ports.append(port.isString() ? port.toString() : QString::number(port.toInt()));
    result.mac = item.value(QStringLiteral("mac_address")).toString();
    result.deviceType = item.value(QStringLiteral("device_type")).toString();
    result.typeReason = item.value(QStringLiteral("type_reason")).toString();
    result.state = item.value(QStringLiteral("state")).toString(QStringLiteral("done"));
    result.icon = item.value(QStringLiteral("icon")).toString();
    for (const QJsonValue &value : item.value(QStringLiteral("probes")).toArray()) {
        const QJsonObject probe = value.toObject();
        result.probes.append({QStringLiteral("%1:%2")
                                  .arg(probe.value(QStringLiteral("protocol")).toString().toUpper())
                                  .arg(probe.value(QStringLiteral("port")).toInt()),
                              probe.value(QStringLiteral("state")).toString()});
    }
    return result;
}

// --- Дерево результатов ----------------------------------------------------------------------

IPScannerTree::IPScannerTree(QWidget *parent)
    : QTreeView(parent), m_model(new QStandardItemModel(this)), m_proxy(new ScannerSortProxyModel(this))
{
    // Номера колонок постоянны: по ним сохраняется сортировка.
    m_model->setHorizontalHeaderLabels({QStringLiteral("Имя хоста"), QStringLiteral("IP-адрес"), QStringLiteral("Порты"),
                                        QStringLiteral("MAC-адрес"), QStringLiteral("Тип"), QStringLiteral("Состояние")});
    // Вид показывает сортированную копию; отметки и раскрытие в модели сортировка не трогает.
    m_proxy->setSourceModel(m_model);
    setModel(m_proxy);
    m_model->setSortRole(SortRole);
    setHeaderHidden(false);
    setAnimated(false);
    setUniformRowHeights(true);
    setExpandsOnDoubleClick(false);
    setAllColumnsShowFocus(true);
    setAlternatingRowColors(true);
    setIndentation(20);
    setRootIsDecorated(true);
    setSortingEnabled(true);

    QHeaderView *headerView = header();
    headerView->setStretchLastSection(true);
    headerView->setSectionsClickable(true);
    headerView->setSortIndicatorShown(true);
    setColumnWidth(0, 170);
    setColumnWidth(1, 110);
    setColumnWidth(2, 80);
    setColumnWidth(3, 125);
    setColumnWidth(4, 150);
    headerView->setMinimumSectionSize(70);
    setColumnWidth(5, 180);

    connect(m_model, &QStandardItemModel::itemChanged, this, &IPScannerTree::onItemChanged);
    setContextMenuPolicy(Qt::CustomContextMenu);
    connect(this, &QWidget::customContextMenuRequested, this, [this](const QPoint &pos) {
        QMenu *menu = buildTypeMenu();
        menu->exec(viewport()->mapToGlobal(pos));
        menu->deleteLater();
    });
}

void IPScannerTree::sortRecursive(int column, Qt::SortOrder order)
{
    // Папки между собой - по имени (sortChildren проходит и вложенные строки), хосты в
    // виде - по колонке через прокси.
    setSortingEnabled(false);
    if (m_model->rowCount() > 1)
        m_model->invisibleRootItem()->sortChildren(0, order);
    updateSortIndicators(column, order);
    m_proxy->sort(column, order);
    setSortingEnabled(true);
}

void IPScannerTree::updateSortIndicators(int column, Qt::SortOrder order)
{
    const QSignalBlocker blocker(header());
    header()->setSortIndicator(column, order);
}

void IPScannerTree::applySavedSort(int column, Qt::SortOrder order)
{
    sortRecursive(column, order);
    updateSortIndicators(column, order);
}

void IPScannerTree::onItemChanged(QStandardItem *item)
{
    // itemChanged приходит и на значки, тексты и подсказки при каждой пробе; дальше
    // идём только при новой отметке.
    const QVariant last = item->data(LastCheckRole);
    if (!last.isValid())
        return;
    const Qt::CheckState state = item->checkState();
    if (last.toInt() == static_cast<int>(state))
        return;
    item->setData(static_cast<int>(state), LastCheckRole);
    if (item->isCheckable() && state != Qt::PartiallyChecked) {
        if (isFolderItem(item))
            setChildrenCheckState(item, state);
        else if (isHostItem(item))
            updateParentCheckState(item);
    }
}

void IPScannerTree::setChildrenCheckState(QStandardItem *parent, Qt::CheckState state)
{
    {
        // Массовая отметка без пересчёта соседей после каждого хоста.
        const QSignalBlocker blocker(m_model);
        QList<QStandardItem *> stack{parent};
        while (!stack.isEmpty()) {
            QStandardItem *current = stack.takeLast();
            for (int row = 0; row < current->rowCount(); ++row) {
                QStandardItem *child = current->child(row);
                if (!child)
                    continue;
                child->setData(static_cast<int>(state), LastCheckRole);
                child->setCheckState(state);
                if (isFolderItem(child))
                    stack.append(child);
            }
        }
    }
    updateParentCheckState(parent);
    viewport()->update();
}

void IPScannerTree::updateParentCheckState(QStandardItem *child)
{
    QStandardItem *parent = child->parent();
    if (!parent)
        return;
    int checked = 0;
    const int total = parent->rowCount();
    for (int row = 0; row < total; ++row)
        if (const QStandardItem *item = parent->child(row); item && item->checkState() == Qt::Checked)
            ++checked;
    const Qt::CheckState state = checked == 0 ? Qt::Unchecked : checked == total ? Qt::Checked : Qt::PartiallyChecked;
    parent->setCheckState(state);
    // Отметка папки, выставленная пересчётом при заблокированных сигналах модели, - тоже
    // обработанное состояние: следующий щелчок по папке снимет или поставит отметки хостов.
    parent->setData(static_cast<int>(state), LastCheckRole);
    updateParentCheckState(parent);
}

void IPScannerTree::clearTree()
{
    // Удаляются только строки: заголовки и роль сортировки остаются.
    m_hosts.clear();
    m_folders.clear();
    m_model->removeRows(0, m_model->rowCount());
}

QStandardItem *IPScannerTree::addFolder(const QString &name)
{
    QStandardItem *folder = makeTreeItem(name, true);
    folder->setData(sortKey(name), SortRole);
    m_folders.insert(name, folder);
    m_model->appendRow(folder);
    return folder;
}

QString IPScannerTree::stateText(bool online, const QString &state)
{
    if (state == QLatin1String("unverified"))
        return QStringLiteral("Не проверен в этом скане");
    if (state == QLatin1String("scan") || state == QLatin1String("scan2"))
        return online ? QStringLiteral("Уточнение данных…") : QStringLiteral("Проверяется…");
    return online ? QStringLiteral("Доступен") : QStringLiteral("Не ответил");
}

QString IPScannerTree::typeTooltip(const QString &type, const QString &reason)
{
    if (reason.isEmpty())
        return type;
    return QStringLiteral("%1\nПризнаки: %2").arg(type, reason);
}

void IPScannerTree::addDevice(QStandardItem *folder, const ScanHostResult &result)
{
    const QString name = result.hostname.isEmpty() ? result.host : result.hostname;
    QStandardItem *deviceItem = makeTreeItem(name, false);
    QJsonObject device{{QStringLiteral("name"), name}, {QStringLiteral("host"), result.host}};
    if (!result.mac.isEmpty())
        device.insert(QStringLiteral("mac_address"), result.mac);
    deviceItem->setData(device, DeviceRole);

    const QString ports = portsText(result.ports);
    QStandardItem *ipItem = makeCell(result.host);
    QStandardItem *portsItem = makeCell(ports);
    QStandardItem *macItem = makeCell(result.mac);
    QStandardItem *typeItem = makeCell(result.deviceType);
    QStandardItem *stateItem = makeCell(stateText(result.online, result.state));
    stateItem->setData(sortKey(stateItem->text()), SortRole);
    if (!result.deviceType.isEmpty())
        typeItem->setToolTip(typeTooltip(result.deviceType, result.typeReason));
    else if (result.state == QLatin1String("scan"))
        typeItem->setToolTip(QStringLiteral("Определение типа…"));

    deviceItem->setData(sortKey(name), SortRole);
    ipItem->setData(scannerZeroPadIp(result.host), SortRole);
    portsItem->setData(scannerPortsSortKey(ports), SortRole);
    macItem->setData(sortKey(result.mac), SortRole);
    typeItem->setData(sortKey(result.deviceType), SortRole);

    deviceItem->setData(result.online ? QStringLiteral("online") : QStringLiteral("offline"), ScanStateRole);
    m_hosts.insert(result.host, deviceItem);
    QList<QStandardItem *> cells{deviceItem, ipItem, portsItem, macItem, typeItem, stateItem};
    if (m_model->columnCount() > ColStream)
        cells.append(makeCell(QString()));
    folder->appendRow(cells);
    expand(m_proxy->mapFromSource(folder->index()));
    deviceItem->setIcon(icons::icon(result.icon));
}

void IPScannerTree::updateDevice(QStandardItem *folder, const ScanHostResult &result)
{
    QStandardItem *existing = m_hosts.value(result.host);
    if (!existing) {
        addDevice(folder, result);
        return;
    }
    QStandardItem *parent = existing->parent();
    const int row = existing->row();
    const QString name = result.hostname.isEmpty() ? result.host : result.hostname;
    existing->setData(result.online ? QStringLiteral("online") : QStringLiteral("offline"), ScanStateRole);
    if (QStandardItem *status = parent->child(row, ColState)) {
        status->setText(stateText(result.online, result.state));
        status->setData(sortKey(status->text()), SortRole);
    }
    existing->setToolTip(result.online ? QStringLiteral("Ответил") : QStringLiteral("Проверен, не ответил"));
    existing->setText(name);
    existing->setData(sortKey(name), SortRole);
    if (QStandardItem *ipItem = parent->child(row, ColIp)) {
        ipItem->setText(result.host);
        ipItem->setData(scannerZeroPadIp(result.host), SortRole);
    }
    const QString ports = portsText(result.ports);
    if (QStandardItem *portsItem = parent->child(row, ColPorts)) {
        portsItem->setText(ports);
        portsItem->setData(scannerPortsSortKey(ports), SortRole);
    }
    // Офлайн-итог (MAC пустой) стирает прежний MAC.
    if (QStandardItem *macItem = parent->child(row, ColMac)) {
        macItem->setText(result.mac);
        macItem->setData(sortKey(result.mac), SortRole);
    }
    QStandardItem *typeItem = parent->child(row, ColType);
    if (!result.deviceType.isEmpty()) {
        if (typeItem) {
            typeItem->setText(result.deviceType);
            typeItem->setData(sortKey(result.deviceType), SortRole);
            typeItem->setToolTip(typeTooltip(result.deviceType, result.typeReason));
        }
    } else if (typeItem) {
        if (result.state == QLatin1String("scan")) {
            // Этап анализа: тип определяется заново.
            typeItem->setText(QString());
            typeItem->setData(QString(), SortRole);
            typeItem->setToolTip(QStringLiteral("Определение типа…"));
        } else if (result.state == QLatin1String("done")) {
            // Офлайн-итог или тип не определён: прежний тип стирается.
            typeItem->setText(QString());
            typeItem->setData(QString(), SortRole);
            typeItem->setToolTip(QString());
        }
    }
    existing->setIcon(icons::icon(result.icon));
    // Хост импорта совпадает с показанным: имя - найденное, host - всегда IP.
    QJsonObject device{{QStringLiteral("name"), name}, {QStringLiteral("host"), result.host}};
    if (!result.mac.isEmpty())
        device.insert(QStringLiteral("mac_address"), result.mac);
    existing->setData(device, DeviceRole);
}

void IPScannerTree::addStreamColumn()
{
    if (m_model->columnCount() > ColStream)
        return;
    m_model->setColumnCount(ColStream + 1);
    m_model->setHorizontalHeaderItem(ColStream, new QStandardItem(QStringLiteral("Поток")));
    setColumnWidth(ColState, 130);
    setColumnWidth(ColStream, 260);
}

void IPScannerTree::setStream(const QString &host, const QJsonObject &stream, bool check)
{
    QStandardItem *item = m_hosts.value(host);
    QStandardItem *cell = item ? item->parent()->child(item->row(), ColStream) : nullptr;
    if (!cell)
        return;
    const QString status = stream.value(QStringLiteral("status")).toString();
    const QString kind = stream.value(QStringLiteral("kind")).toString();
    const QString address = stream.value(QStringLiteral("address")).toString();
    // Порядок сортировки: найденные, затем те, кому нужны данные для входа или путь, в конце - без потоков.
    int order = 4;
    QString text;
    if (status == QLatin1String("found")) {
        order = 0;
        text = QStringLiteral("%1 · %2").arg(kind, address);
        if (stream.value(QStringLiteral("known")).toBool())
            text += QStringLiteral(" (уже в списке)");
    } else if (status == QLatin1String("auth")) {
        order = 1;
        text = QStringLiteral("%1 · нужен вход").arg(kind);
    } else if (status == QLatin1String("not_found")) {
        order = 2;
        text = QStringLiteral("%1 · путь не найден").arg(kind);
    } else if (status == QLatin1String("none")) {
        text = QStringLiteral("Нет");
    } else {
        order = 3;
        text = QStringLiteral("Ошибка");
    }
    cell->setText(text);
    cell->setToolTip(stream.value(QStringLiteral("message")).toString());
    cell->setData(stream, StreamRole);
    cell->setData(QString::number(order) + sortKey(text), SortRole);
    if (check && order == 0)
        item->setCheckState(Qt::Checked);
}

void IPScannerTree::clearStreams()
{
    for (const QStandardItem *item : std::as_const(m_hosts)) {
        QStandardItem *cell = item->parent()->child(item->row(), ColStream);
        if (!cell || cell->text().isEmpty())
            continue;
        cell->setText(QString());
        cell->setToolTip(QString());
        cell->setData(QVariant(), StreamRole);
        cell->setData(QString(), SortRole);
    }
}

QList<QJsonObject> IPScannerTree::checkedDevices() const
{
    QList<QJsonObject> devices;
    std::function<void(const QStandardItem *)> collect = [&](const QStandardItem *item) {
        if (isFolderItem(item)) {
            for (int row = 0; row < item->rowCount(); ++row)
                collect(item->child(row));
        } else if (isHostItem(item) && item->checkState() == Qt::Checked) {
            if (item->data(ScanStateRole).toString() != QLatin1String("online"))
                return;
            QJsonObject device = item->data(DeviceRole).toJsonObject();
            if (const QStandardItem *cell = item->parent()->child(item->row(), ColStream)) {
                const QJsonObject stream = cell->data(StreamRole).toJsonObject();
                const QString address = stream.value(QStringLiteral("address")).toString();
                const QString credential = stream.value(QStringLiteral("credential_iid")).toString();
                if (!address.isEmpty())
                    device.insert(QStringLiteral("stream_address"), address);
                if (!credential.isEmpty())
                    device.insert(QStringLiteral("stream_credential_iid"), credential);
            }
            devices.append(device);
        }
    };
    for (int row = 0; row < m_model->rowCount(); ++row)
        collect(m_model->item(row));
    return devices;
}

QList<QPair<QString, QList<QStandardItem *>>> IPScannerTree::devicesByType() const
{
    QList<QPair<QString, QList<QStandardItem *>>> grouped;
    std::function<void(QStandardItem *)> collect = [&](QStandardItem *item) {
        if (isFolderItem(item)) {
            for (int row = 0; row < item->rowCount(); ++row)
                if (QStandardItem *child = item->child(row))
                    collect(child);
            return;
        }
        if (!isHostItem(item) || !item->parent())
            return;
        const QStandardItem *typeItem = item->parent()->child(item->row(), ColType);
        const QString type = typeItem ? typeItem->text().trimmed() : QString();
        if (type.isEmpty())
            return;
        for (auto &group : grouped) {
            if (group.first == type) {
                group.second.append(item);
                return;
            }
        }
        grouped.append({type, {item}});
    };
    for (int row = 0; row < m_model->rowCount(); ++row)
        if (QStandardItem *top = m_model->item(row))
            collect(top);
    return grouped;
}

int IPScannerTree::checkDevicesByType(const QString &type)
{
    // Только добавляет отметки, остальные хосты не трогает.
    int checked = 0;
    for (const auto &group : devicesByType()) {
        if (group.first != type)
            continue;
        for (QStandardItem *item : group.second) {
            if (item->checkState() != Qt::Checked) {
                item->setCheckState(Qt::Checked);
                ++checked;
            }
        }
    }
    return checked;
}

QMenu *IPScannerTree::buildTypeMenu()
{
    auto grouped = devicesByType();
    auto *menu = new QMenu(this);
    QAction *title = menu->addAction(QStringLiteral("Выберите тип устройства"));
    title->setEnabled(false);
    menu->addSeparator();
    if (grouped.isEmpty()) {
        menu->addAction(QStringLiteral("Нет найденных типов"))->setEnabled(false);
        return menu;
    }
    std::stable_sort(grouped.begin(), grouped.end(),
                     [](const auto &a, const auto &b) { return a.first.toCaseFolded() < b.first.toCaseFolded(); });
    for (const auto &group : grouped) {
        const QString type = group.first;
        QAction *action = menu->addAction(QStringLiteral("%1 (%2)").arg(type).arg(group.second.size()));
        connect(action, &QAction::triggered, this, [this, type] { checkDevicesByType(type); });
    }
    return menu;
}

// --- Редактор портов -------------------------------------------------------------------------

PortsEditorDialog::PortsEditorDialog(const ScannerPorts &ports, QWidget *parent) : QDialog(parent), m_ports(ports)
{
    setSizeGripEnabled(true);
    setWindowTitle(QStringLiteral("Редактирование портов для сканирования"));
    setMinimumSize(400, 300);
    auto *layout = new QVBoxLayout(this);

    m_table = new QTableWidget;
    m_table->setColumnCount(2);
    m_table->setItemDelegateForColumn(0, new PortNumberDelegate(m_table));
    m_table->setHorizontalHeaderLabels({QStringLiteral("Порт"), QStringLiteral("Включен")});
    m_table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Interactive);
    m_table->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    layout->addWidget(m_table);

    auto *buttons = new QHBoxLayout;
    auto *add = new QPushButton(QStringLiteral("Добавить"));
    auto *remove = new QPushButton(QStringLiteral("Удалить"));
    auto *saveButton = new QPushButton(QStringLiteral("Применить"));
    auto *cancel = new QPushButton(QStringLiteral("Отмена"));
    buttons->addWidget(add);
    buttons->addWidget(remove);
    buttons->addStretch();
    buttons->addWidget(saveButton);
    buttons->addWidget(cancel);
    layout->addLayout(buttons);

    connect(add, &QPushButton::clicked, this, &PortsEditorDialog::addPort);
    connect(remove, &QPushButton::clicked, this, &PortsEditorDialog::removeSelected);
    connect(saveButton, &QPushButton::clicked, this, &PortsEditorDialog::save);
    connect(cancel, &QPushButton::clicked, this, &QDialog::reject);
    loadPorts();
}

void PortsEditorDialog::addPortRow(int port, bool enabled)
{
    const int row = m_table->rowCount();
    m_table->insertRow(row);
    auto *item = new QTableWidgetItem(QString::number(port));
    item->setFlags(item->flags() | Qt::ItemIsEditable);
    m_table->setItem(row, 0, item);
    m_table->setCellWidget(row, 1, centeredCheck(enabled));
}

void PortsEditorDialog::loadPorts()
{
    m_table->setRowCount(0);
    ScannerPorts sorted = m_ports;
    std::sort(sorted.begin(), sorted.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
    for (const auto &[port, enabled] : sorted)
        addPortRow(port, enabled);
}

void PortsEditorDialog::addPort()
{
    bool ok = false;
    const int port = QInputDialog::getInt(this, QStringLiteral("Добавить порт"), QStringLiteral("Номер порта:"), 1, 1, 65535,
                                          1, &ok);
    if (!ok)
        return;
    for (int row = 0; row < m_table->rowCount(); ++row) {
        if (const QTableWidgetItem *item = m_table->item(row, 0); item && item->text().trimmed() == QString::number(port)) {
            QMessageBox::warning(this, QStringLiteral("Внимание"), QStringLiteral("Порт %1 уже существует.").arg(port));
            return;
        }
    }
    addPortRow(port, true);
}

void PortsEditorDialog::removeSelected()
{
    QList<int> rows;
    for (const QModelIndex &index : m_table->selectionModel()->selectedIndexes())
        if (!rows.contains(index.row()))
            rows.append(index.row());
    if (rows.isEmpty()) {
        QMessageBox::information(this, QStringLiteral("Инфо"), QStringLiteral("Выберите строку для удаления."));
        return;
    }
    std::sort(rows.begin(), rows.end(), std::greater<int>());
    for (const int row : rows)
        m_table->removeRow(row);
}

void PortsEditorDialog::save()
{
    ScannerPorts ports;
    for (int row = 0; row < m_table->rowCount(); ++row) {
        const QTableWidgetItem *item = m_table->item(row, 0);
        if (!item)
            continue;
        bool ok = false;
        const int port = item->text().trimmed().toInt(&ok);
        if (!ok) {
            QMessageBox::warning(this, QStringLiteral("Ошибка"), QStringLiteral("Неверный номер порта в строке %1.").arg(row + 1));
            return;
        }
        const bool duplicate = std::any_of(ports.begin(), ports.end(), [port](const auto &pair) { return pair.first == port; });
        if (port < 1 || port > 65535 || duplicate) {
            QMessageBox::warning(this, QStringLiteral("Ошибка"),
                                 QStringLiteral("Порт в строке %1: допустимы уникальные значения 1..65535.").arg(row + 1));
            return;
        }
        const QWidget *cell = m_table->cellWidget(row, 1);
        const QCheckBox *check = cell ? cell->findChild<QCheckBox *>() : nullptr;
        ports.append({port, check && check->isChecked()});
    }
    if (ports.isEmpty() &&
        QMessageBox::question(this, QStringLiteral("Подтверждение"), QStringLiteral("Использовать пустой список портов?"),
                              QMessageBox::Yes | QMessageBox::No) != QMessageBox::Yes)
        return;
    m_ports = ports;
    accept();
}

// --- Окно сканера ----------------------------------------------------------------------------

IPScannerDialog::IPScannerDialog(CoreConnection *connection, QWidget *parent) : QDialog(parent), m_connection(connection)
{
    setSizeGripEnabled(true);
    setWindowTitle(QStringLiteral("Сканер хостов"));
    initUi();
    // Окно само слушает ядро: его открывают главное окно, настройки камер и мастер настройки.
    connect(m_connection, &CoreConnection::eventReceived, this, [this](const QJsonObject &event) {
        handleEvent(event.value(QStringLiteral("type")).toString(), event.value(QStringLiteral("data")).toObject());
    });
    connect(m_connection, &CoreConnection::stateChanged, this, [this](CoreConnection::State state) {
        if (state != CoreConnection::State::Connected)
            connectionLost();
    });
    loadSettings(false);
}

QRadioButton *IPScannerDialog::radio(int id) const
{
    return id == 1 ? m_radio1 : id == 2 ? m_radio2 : m_radio3;
}

void IPScannerDialog::initUi()
{
    setMinimumSize(720, 540);
    resize(980, 720);

    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(12, 12, 12, 12);
    layout->setSpacing(10);
    auto *controlsLayout = new QVBoxLayout;
    m_controlsLayout = controlsLayout;
    controlsLayout->setSpacing(6);
    controlsLayout->setAlignment(Qt::AlignTop);

    // Диапазон сканирования.
    auto *rangeGroup = new QWidget;
    auto *rangeLayout = new QVBoxLayout(rangeGroup);
    rangeLayout->setContentsMargins(0, 0, 0, 0);
    rangeLayout->setSpacing(6);
    auto *ipLabel = new QLabel(QStringLiteral("IP-адрес / подсеть / диапазон:"));
    m_ipInput = new QLineEdit;
    m_ipInput->setPlaceholderText(QStringLiteral("192.168.1.0/24 · 192.168.1.1-15 · 192.168.1.1-192.168.1.254"));
    m_ipInput->setToolTip(QStringLiteral("Подсеть: 192.168.1.0/24\n"
                                         "Короткий диапазон: 192.168.1.1-15\n"
                                         "Полный диапазон: 192.168.1.1-192.168.1.254\n"
                                         "Одиночный IP: 192.168.1.1"));
    rangeLayout->addWidget(ipLabel);
    auto *launchRow = new QHBoxLayout;
    launchRow->addWidget(m_ipInput, 1);
    m_scanButton = new QToolButton;
    m_scanButton->setText(QStringLiteral("Сканировать"));
    m_scanButton->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    m_scanButton->setAutoRaise(false);
    m_scanButton->setIcon(icons::icon(QStringLiteral("menu_scanner")));
    m_scanButton->setProperty("dnoIconKey", QStringLiteral("menu_scanner"));
    m_scanButton->setIconSize(QSize(28, 28));
    m_scanButton->setFixedHeight(m_ipInput->sizeHint().height() + 4);
    connect(m_scanButton, &QToolButton::clicked, this, &IPScannerDialog::onScanButtonClicked);
    launchRow->addWidget(m_scanButton);
    rangeLayout->addLayout(launchRow);
    m_rangeHint = new QLabel;
    m_rangeHint->setWordWrap(true);
    controlsLayout->addWidget(m_rangeHint);
    connect(m_ipInput, &QLineEdit::textChanged, this, &IPScannerDialog::updateRangeHint);
    connect(m_ipInput, &QLineEdit::textEdited, this, [this] { m_userEditedRange = true; });
    connect(m_ipInput, &QLineEdit::returnPressed, this, &IPScannerDialog::onScanButtonClicked);

    auto *scanLabel = new QLabel(QStringLiteral("Тип сканирования:"));
    m_portCombo = new CheckableComboBox;

    auto *scanFrame = new QFrame;
    auto *scanLayout = new QGridLayout;
    scanLayout->setContentsMargins(0, 0, 0, 0);
    scanLayout->setHorizontalSpacing(6);
    scanLayout->setVerticalSpacing(4);
    m_radio1 = new QRadioButton(QStringLiteral("ICMP"));
    m_radio2 = new QRadioButton(QStringLiteral("По открытым TCP-портам"));
    m_radio3 = new QRadioButton(QStringLiteral("ICMP + TCP"));
    m_radio3->setToolTip(QStringLiteral("Хост найден, если отвечает ICMP или хотя бы один выбранный TCP-порт. "
                                        "TCP проверяется после отсутствия ICMP-ответа."));
    scanLayout->addWidget(m_radio3, 0, 3);
    m_radio1->setChecked(true);
    scanLayout->addWidget(m_radio1, 0, 1, Qt::AlignLeft | Qt::AlignVCenter);
    scanLayout->addWidget(m_radio2, 0, 2, Qt::AlignLeft | Qt::AlignVCenter);
    scanFrame->setLayout(scanLayout);
    scanLayout->addWidget(scanLabel, 0, 0);
    scanLayout->setColumnStretch(4, 1);

    auto *portEditContainer = new QWidget;
    auto *portEditLayout = new QHBoxLayout(portEditContainer);
    portEditLayout->setContentsMargins(0, 0, 0, 0);
    portEditLayout->setSpacing(6);
    m_editPortsButton = new QPushButton(QStringLiteral("Редактировать порты"));
    m_editPortsButton->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Preferred);
    m_portCombo->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    connect(m_editPortsButton, &QPushButton::clicked, this, &IPScannerDialog::openPortsEditor);
    portEditLayout->addWidget(m_portCombo);
    portEditLayout->addWidget(m_editPortsButton);
    portEditLayout->setStretch(0, 1);
    portEditLayout->setStretch(1, 0);
    portEditLayout->setAlignment(Qt::AlignVCenter);
    portEditContainer->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    controlsLayout->addWidget(scanFrame);

    m_radioGroup = new QButtonGroup(this);
    m_radioGroup->addButton(m_radio1, 1);
    m_radioGroup->addButton(m_radio2, 2);
    m_radioGroup->addButton(m_radio3, 3);
    connect(m_radioGroup, &QButtonGroup::buttonClicked, this, &IPScannerDialog::radioGroupClicked);
    m_portCombo->setEnabled(false);
    connect(m_portCombo, &CheckableComboBox::itemCheckStateChanged, this, [this](const QString &text, bool checked) {
        const int port = text.toInt();
        for (auto &pair : m_ports)
            if (pair.first == port)
                pair.second = checked;
    });
    layout->addWidget(rangeGroup);

    // Параметры.
    auto *paramsGroup = new QWidget;
    auto *paramsLayout = new QVBoxLayout(paramsGroup);
    paramsLayout->setSpacing(6);
    paramsLayout->setContentsMargins(0, 0, 0, 0);
    paramsLayout->setAlignment(Qt::AlignTop);

    auto *threadsRow = new QHBoxLayout;
    threadsRow->setSpacing(8);
    auto *threadsLabel = new QLabel(QStringLiteral("Потоки:"));
    m_threadsSlider = new ThreadCountSlider(32);
    threadsRow->addWidget(threadsLabel);
    threadsRow->addWidget(m_threadsSlider, 1);

    // Галочки в строку с переносом при сужении окна.
    auto *optionsLayout = new FlowLayout(nullptr, 0, 12);
    m_checkResolveNames = new QCheckBox(QStringLiteral("Имена (DNS / NetBIOS)"));
    m_checkResolveNames->setChecked(true);
    m_checkResolveMac = new QCheckBox(QStringLiteral("Определять MAC-адреса"));
    m_checkResolveMac->setChecked(true);
    optionsLayout->addWidget(m_checkResolveNames);
    optionsLayout->addWidget(m_checkResolveMac);
    m_checkResolveType = new QCheckBox(QStringLiteral("Определять тип устройства"));
    m_checkResolveType->setChecked(true);
    m_checkResolveType->setToolTip(
        QStringLiteral("Добавляет столбец «Тип» (роутер, точка доступа, принтер и т.д.) по hostname/MAC"));
    m_checkUsePortSignatures = new QCheckBox(QStringLiteral("Уточнять тип по открытым портам"));
    m_checkUsePortSignatures->setChecked(true);
    m_checkUsePortSignatures->setToolTip(
        QStringLiteral("Использовать открытые порты для уточнения типа (для точек доступа: 22/80/443/11100 + баннер). "
                       "Если выключено - фаза портовых проб и опрос баннеров пропускаются, "
                       "тип определяется только по hostname/MAC/TTL, скан идет быстрее."));
    optionsLayout->addWidget(m_checkResolveType);
    m_checkUdpProbes = new QCheckBox(QStringLiteral("UDP-пробы (NetBIOS / SNMP public)"));
    m_checkUdpProbes->setChecked(true);
    m_checkUdpProbes->setToolTip(QStringLiteral("Дополнительные запросы NBSTAT и SNMPv1 GET sysDescr с community public. "
                                                "Отсутствие ответа считается неизвестным состоянием, не закрытым портом."));
    controlsLayout->addLayout(optionsLayout);

    m_advancedToggle = new QToolButton;
    m_advancedToggle->setText(QStringLiteral("Дополнительно"));
    m_advancedToggle->setCheckable(true);
    m_advancedToggle->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    m_advancedToggle->setArrowType(Qt::RightArrow);
    paramsLayout->addWidget(m_advancedToggle, 0, Qt::AlignLeft);
    m_advancedPanel = new QWidget;
    auto *advancedLayout = new QGridLayout(m_advancedPanel);
    advancedLayout->setContentsMargins(12, 0, 0, 0);
    advancedLayout->setHorizontalSpacing(20);
    advancedLayout->setColumnStretch(0, 1);
    advancedLayout->setColumnStretch(1, 1);
    advancedLayout->setColumnStretch(2, 1);
    advancedLayout->addLayout(threadsRow, 0, 0);
    auto *pingTimeoutRow = new QHBoxLayout;
    pingTimeoutRow->setSpacing(8);
    pingTimeoutRow->addWidget(new QLabel(QStringLiteral("Таймаут ICMP:")));
    m_pingTimeoutSlider = new QSlider(Qt::Horizontal);
    // Единица шкалы - 100 мс, в том числе при перемещении мышью.
    m_pingTimeoutSlider->setRange(1, 100);
    m_pingTimeoutSlider->setSingleStep(1);
    m_pingTimeoutSlider->setPageStep(1);
    m_pingTimeoutValueLabel = new QLabel;
    m_pingTimeoutValueLabel->setMinimumWidth(m_pingTimeoutValueLabel->fontMetrics().horizontalAdvance(QStringLiteral("10000 мс")));
    setPingTimeoutValue(1000);
    m_pingTimeoutSlider->setToolTip(QStringLiteral("Время ожидания ICMP-ответа только при сканировании хостов. Шаг: 100 мс."));
    connect(m_pingTimeoutSlider, &QSlider::valueChanged, this, [this](int step) {
        // Черновик таймаута до «Сканировать», без записи настроек.
        m_pingTimeoutMs = step * 100;
        m_pingTimeoutValueLabel->setText(QStringLiteral("%1 мс").arg(m_pingTimeoutMs));
    });
    pingTimeoutRow->addWidget(m_pingTimeoutSlider, 1);
    pingTimeoutRow->addWidget(m_pingTimeoutValueLabel);
    advancedLayout->addLayout(pingTimeoutRow, 0, 1);
    auto *pingBackendRow = new QHBoxLayout;
    pingBackendRow->addWidget(new QLabel(QStringLiteral("Способ пинга:")));
    m_pingBackendCombo = new QComboBox;
    m_pingBackendCombo->addItem(QStringLiteral("Системный ping"), QStringLiteral("system"));
    m_pingBackendCombo->addItem(QStringLiteral("Библиотека"), QStringLiteral("icmplib"));
    m_pingBackendCombo->setToolTip(QStringLiteral("Способ ICMP-проверки только для сканера IP. Библиотека не получает TTL: "
                                                  "признак ОС по TTL отсутствует; определение по имени, MAC и портам сохраняется."));
    pingBackendRow->addWidget(m_pingBackendCombo, 1);
    advancedLayout->addLayout(pingBackendRow, 0, 2);
    m_pingBackendNotice = new QLabel;
    m_pingBackendNotice->setWordWrap(true);
    m_pingBackendNotice->setTextFormat(Qt::PlainText);
    refreshPingBackends();
    const auto onBackend = [this](int index) { m_preferredPingBackend = m_pingBackendCombo->itemData(index).toString(); };
    connect(m_pingBackendCombo, &QComboBox::currentIndexChanged, this, onBackend);
    connect(m_pingBackendCombo, &QComboBox::activated, this, onBackend);
    advancedLayout->addWidget(m_pingBackendNotice, 2, 0, 1, 3);
    advancedLayout->addWidget(m_checkUsePortSignatures, 1, 0);
    advancedLayout->addWidget(m_checkUdpProbes, 1, 1);
    auto *portRow = new QHBoxLayout;
    portRow->addWidget(new QLabel(QStringLiteral("TCP-порты:")));
    portRow->addWidget(portEditContainer, 1);
    advancedLayout->addLayout(portRow, 1, 2);
    m_advancedPanel->setVisible(false);
    connect(m_advancedToggle, &QToolButton::toggled, this, &IPScannerDialog::toggleAdvanced);
    paramsLayout->addWidget(m_advancedPanel);

    // Уточнение по портам доступно только с определением типа; без него колонка «Тип» скрыта.
    connect(m_checkResolveType, &QCheckBox::toggled, this, [this](bool checked) {
        m_checkUsePortSignatures->setEnabled(checked);
        if (m_resultsTree)
            m_resultsTree->setColumnHidden(IPScannerTree::ColType, !checked);
    });
    m_checkUsePortSignatures->setEnabled(m_checkResolveType->isChecked());

    auto *paramsRow = new QHBoxLayout;
    paramsRow->setSpacing(12);
    paramsRow->addLayout(controlsLayout, 1);
    m_motionTracker = new MotionTracker(this);
    m_motionTracker->hide();
    paramsRow->addWidget(m_motionTracker, 0, Qt::AlignTop);
    layout->addLayout(paramsRow);
    layout->addWidget(paramsGroup);

    m_clearButton = new QPushButton(QStringLiteral("Очистить результаты"));
    connect(m_clearButton, &QPushButton::clicked, this, &IPScannerDialog::clearResults);

    m_statusLabel = new QLabel(QStringLiteral("Готово к сканированию"));
    m_statusLabel->setWordWrap(true);
    layout->addWidget(m_statusLabel);
    m_progressBar = new QProgressBar;
    m_progressBar->setVisible(false);
    m_progressBar->setTextVisible(false);
    m_progressBar->setMaximumHeight(8);
    layout->addWidget(m_progressBar);

    auto *resultTools = new QHBoxLayout;
    m_searchInput = new QLineEdit;
    m_searchInput->setPlaceholderText(QStringLiteral("Поиск по имени, IP или MAC"));
    m_typeFilter = new QComboBox;
    m_typeFilter->addItem(QStringLiteral("Все типы"), QString());
    m_typeFilter->setMinimumContentsLength(10);
    m_typeFilter->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    m_selectAllButton = new QPushButton(QStringLiteral("Отметить все"));
    m_selectAllButton->setToolTip(QStringLiteral("Отметить доступные хосты, соответствующие текущему фильтру."));
    m_selectNoneButton = new QPushButton(QStringLiteral("Снять отметки"));
    resultTools->addWidget(m_searchInput, 1);
    resultTools->addWidget(m_typeFilter);
    resultTools->addWidget(m_selectAllButton);
    resultTools->addWidget(m_selectNoneButton);
    layout->addLayout(resultTools);

    m_resultsTree = new IPScannerTree;
    m_resultsTree->setColumnHidden(IPScannerTree::ColType, !m_checkResolveType->isChecked());
    // Сортировка по умолчанию до прихода настроек: колонка «IP-адрес» по возрастанию.
    m_resultsTree->applySavedSort(IPScannerTree::ColIp, Qt::AscendingOrder);
    connect(m_resultsTree->header(), &QHeaderView::sortIndicatorChanged, this, &IPScannerDialog::onSortIndicatorChanged);
    layout->addWidget(m_resultsTree, 1);

    connect(m_searchInput, &QLineEdit::textChanged, this, &IPScannerDialog::filterResults);
    connect(m_typeFilter, &QComboBox::currentIndexChanged, this, &IPScannerDialog::filterResults);
    connect(m_selectAllButton, &QPushButton::clicked, this, [this] { markResults(true); });
    connect(m_selectNoneButton, &QPushButton::clicked, this, [this] { markResults(false); });
    connect(m_checkResolveMac, &QCheckBox::toggled, this,
            [this](bool checked) { m_resultsTree->setColumnHidden(IPScannerTree::ColMac, !checked); });
    m_summaryTimer.setSingleShot(true);
    m_summaryTimer.setInterval(120);
    connect(&m_summaryTimer, &QTimer::timeout, this, &IPScannerDialog::refreshResultSummary);
    QStandardItemModel *model = m_resultsTree->sourceModel();
    connect(model, &QStandardItemModel::itemChanged, this, &IPScannerDialog::scheduleResultSummary);
    connect(model, &QStandardItemModel::rowsInserted, this, &IPScannerDialog::scheduleResultSummary);
    connect(model, &QStandardItemModel::rowsRemoved, this, &IPScannerDialog::scheduleResultSummary);

    auto *summaryRow = new QHBoxLayout;
    m_selectionLabel = new QLabel(QStringLiteral("Показано: 0 · Отмечено: 0"));
    summaryRow->addWidget(m_selectionLabel, 1);
    summaryRow->addWidget(m_clearButton);
    layout->addLayout(summaryRow);

    // Экспорт слева, добавление и закрытие справа.
    auto *importRow = new QHBoxLayout;
    m_exportButton = new QPushButton(QStringLiteral("Экспорт…"));
    m_exportButton->setToolTip(QStringLiteral("Сохранить все результаты текущего фильтра в CSV в порядке сортировки."));
    connect(m_exportButton, &QPushButton::clicked, this, &IPScannerDialog::exportResults);
    importRow->addWidget(m_exportButton);
    m_importButton = new QPushButton(QStringLiteral("Добавить отмеченные · 0"));
    connect(m_importButton, &QPushButton::clicked, this, &IPScannerDialog::exportScannedDevices);
    importRow->addStretch();
    importRow->addWidget(m_importButton);
    auto *closeButton = new QPushButton(QStringLiteral("Закрыть"));
    connect(closeButton, &QPushButton::clicked, this, &QWidget::close);
    importRow->addWidget(closeButton);
    layout->addLayout(importRow);

    for (QPushButton *button : findChildren<QPushButton *>())
        button->setAutoDefault(false);
    updateRangeHint();
    radioGroupClicked();
    refreshResultSummary();
}

// --- Видеопотоки (сканер настроек камер) -----------------------------------------------------

void IPScannerDialog::setCameraMode(CredentialSource *source, const QString &credentialIid, const QStringList &knownHosts)
{
    addKnownHosts(knownHosts);
    if (m_checkStreams)
        return;
    setWindowTitle(QStringLiteral("Сканер хостов - поиск камер"));
    m_resultsTree->addStreamColumn();
    m_searchInput->setPlaceholderText(QStringLiteral("Поиск по имени, IP, MAC или потоку"));
    m_checkStreams = new QCheckBox(QStringLiteral("Искать видеопотоки (RTSP, HTTP, RTMP)"));
    m_checkStreams->setChecked(ClientSettings().boolean(QStringLiteral("scanner_find_streams"), true));
    m_checkStreams->setToolTip(QStringLiteral(
        "После поиска хостов ядро проверяет у каждого порты видео (554, 8554, 10554, 80, 8080, 81, 8081, 8888, 1935) и "
        "подбирает путь потока по известным камерам. Хосты с найденным потоком отмечаются сами и добавляются с готовым "
        "адресом."));
    m_streamCredential = new CredentialSelector(source, true, QStringLiteral("Без входа"));
    m_streamCredential->setCurrentIid(credentialIid);
    m_streamCredential->setToolTip(QStringLiteral(
        "С какими данными входить на камеры. На каждую камеру - одна попытка входа, пароль открытым текстом "
        "найденным хостам не отправляется."));
    auto *label = new QLabel(QStringLiteral("Данные для входа:"));
    auto *row = new QHBoxLayout;
    row->setSpacing(8);
    row->addWidget(m_checkStreams);
    row->addSpacing(12);
    row->addWidget(label);
    row->addWidget(m_streamCredential, 1);
    m_controlsLayout->addLayout(row);
    const auto sync = [this, label](bool checked) {
        label->setEnabled(checked);
        m_streamCredential->setEnabled(checked);
        m_resultsTree->setColumnHidden(IPScannerTree::ColStream, !checked);
    };
    connect(m_checkStreams, &QCheckBox::toggled, this, sync);
    sync(m_checkStreams->isChecked());
    resize(1120, height());
}

void IPScannerDialog::addKnownHosts(const QStringList &hosts)
{
    for (const QString &host : hosts)
        m_knownHosts.insert(host);
}

bool IPScannerDialog::streamsEnabled() const
{
    return m_checkStreams && m_checkStreams->isChecked();
}

void IPScannerDialog::onStreams(const QJsonArray &items)
{
    if (!acceptScanEvent())
        return;
    for (const QJsonValue &value : items) {
        QJsonObject stream = value.toObject();
        const QString host = stream.value(QStringLiteral("host")).toString();
        const bool known = m_knownHosts.contains(host);
        if (known)
            stream.insert(QStringLiteral("known"), true);
        if (stream.value(QStringLiteral("status")).toString() == QLatin1String("found") && !m_streamCredentialIid.isEmpty())
            stream.insert(QStringLiteral("credential_iid"), m_streamCredentialIid);
        m_resultsTree->setStream(host, stream, !known);
    }
}

// Счётчики строки состояния: у сканера камер ещё и найденные видеопотоки.
QString IPScannerDialog::foundText() const
{
    const QString found = QStringLiteral("Найдено: %1").arg(m_found);
    return m_streamsRequested ? found + QStringLiteral(" · Видеопотоков: %1").arg(m_streams) : found;
}

// --- Настройки ядра --------------------------------------------------------------------------

void IPScannerDialog::loadSettings(bool availabilityOnly)
{
    m_connection->get(QStringLiteral("/scanner/settings"), this, [this, availabilityOnly](const ApiResult &result) {
        if (!result.ok)
            return;
        applySettings(result.object(), availabilityOnly && m_loaded);
    });
}

void IPScannerDialog::applySettings(const QJsonObject &settings, bool availabilityOnly)
{
    const QJsonObject icmplib = settings.value(QStringLiteral("icmplib")).toObject();
    m_icmplibAvailable = icmplib.value(QStringLiteral("available")).toBool(true);
    m_icmplibReason = icmplib.value(QStringLiteral("reason")).toString();
    if (availabilityOnly) {
        // Повторное открытие: доступ проверяется заново, выбор окна не меняется.
        if (!m_scanInProgress)
            refreshPingBackends();
        return;
    }
    if (!m_userEditedRange && m_ipInput->text().isEmpty())
        m_ipInput->setText(settings.value(QStringLiteral("default_subnet")).toString(QStringLiteral("192.168.1.0/24")));
    m_threadsSlider->setValue(settings.value(QStringLiteral("thread_count")).toInt(32));
    setPingTimeoutValue(settings.value(QStringLiteral("ping_timeout_ms")).toInt(1000));
    m_preferredPingBackend = settings.value(QStringLiteral("ping_backend")).toString(QStringLiteral("system"));
    refreshPingBackends();
    m_ports.clear();
    for (const QJsonValue &value : settings.value(QStringLiteral("ports")).toArray()) {
        const QJsonArray pair = value.toArray();
        if (pair.size() == 2)
            m_ports.append({pair.at(0).toInt(), pair.at(1).toBool()});
    }
    rebuildPortCombo();
    // Сортировка таблицы - вид окна: хранится у пользователя, не в ядре.
    const ClientSettings client;
    // Сохранённой колонки «Поток» у обычного сканера нет: там остаётся сортировка по IP-адресу.
    int column = client.integer(QStringLiteral("scanner_sort_column"), 1);
    if (column < 0 || column >= m_resultsTree->sourceModel()->columnCount())
        column = IPScannerTree::ColIp;
    const int order = client.integer(QStringLiteral("scanner_sort_order"), 0);
    m_resultsTree->applySavedSort(column, order == 0 ? Qt::AscendingOrder : Qt::DescendingOrder);
    m_loaded = true;
    emit loaded();
}

void IPScannerDialog::refreshPingBackends()
{
    // Доступность обновляется без перезаписи сохранённого выбора.
    auto *model = qobject_cast<QStandardItemModel *>(m_pingBackendCombo->model());
    QStandardItem *library = model->item(1);
    library->setEnabled(m_icmplibAvailable);
    library->setToolTip(m_icmplibReason.isEmpty() ? m_pingBackendCombo->toolTip() : m_icmplibReason);
    {
        const QSignalBlocker blocker(m_pingBackendCombo);
        m_pingBackendCombo->setCurrentIndex(m_preferredPingBackend == QLatin1String("icmplib") && m_icmplibAvailable ? 1 : 0);
    }
    m_pingBackendNotice->setText(m_icmplibAvailable ? QString()
                                                    : QStringLiteral("Библиотека недоступна: %1. Используется системный ping. "
                                                                     "Сохранённое предпочтение не изменено.")
                                                          .arg(m_icmplibReason));
    m_pingBackendNotice->setVisible(!m_icmplibAvailable);
}

void IPScannerDialog::rebuildPortCombo()
{
    const QSignalBlocker blocker(m_portCombo);
    m_portCombo->clear();
    for (const auto &[port, enabled] : m_ports)
        m_portCombo->addCheckableItem(QString::number(port), enabled);
}

void IPScannerDialog::showEvent(QShowEvent *event)
{
    // Повторное открытие окна: доступ к библиотеке ping проверяется заново.
    if (!m_scanInProgress)
        loadSettings(true);
    QDialog::showEvent(event);
}

void IPScannerDialog::toggleAdvanced(bool expanded)
{
    m_advancedPanel->setVisible(expanded);
    m_advancedToggle->setArrowType(expanded ? Qt::DownArrow : Qt::RightArrow);
}

void IPScannerDialog::updateRangeHint()
{
    // Проверяет ядро тем же разбором, что и при скане; устаревший ответ отбрасывается.
    const int seq = ++m_rangeSeq;
    m_connection->request(QByteArrayLiteral("GET"), QStringLiteral("/scanner/range"), QJsonValue(),
                          {{QStringLiteral("text"), m_ipInput->text()}}, this, [this, seq](const ApiResult &result) {
                              if (seq != m_rangeSeq)
                                  return;
                              if (result.ok) {
                                  const QJsonObject data = result.object();
                                  m_rangeHint->setText(QStringLiteral("%1 - %2 · Адресов: %3")
                                                           .arg(data.value(QStringLiteral("first")).toString(),
                                                                data.value(QStringLiteral("last")).toString())
                                                           .arg(data.value(QStringLiteral("count")).toInt()));
                                  m_scanButton->setEnabled(true);
                              } else {
                                  m_rangeHint->setText(QStringLiteral("Проверьте диапазон: %1").arg(result.message));
                                  m_scanButton->setEnabled(m_scanInProgress);
                              }
                          });
}

void IPScannerDialog::setPingTimeoutValue(int value)
{
    // Ползунок показывает ближайший шаг, в настройках остаётся точное значение.
    const QSignalBlocker blocker(m_pingTimeoutSlider);
    m_pingTimeoutSlider->setValue((value + 50) / 100);
    m_pingTimeoutValueLabel->setText(QStringLiteral("%1 мс").arg(value));
    m_pingTimeoutMs = value;
}

void IPScannerDialog::onSortIndicatorChanged(int column, Qt::SortOrder order)
{
    // Порядок сохранится при запуске скана.
    m_resultsTree->sortRecursive(column, order);
}

// --- Фильтр и итоги --------------------------------------------------------------------------

void IPScannerDialog::filterResults()
{
    m_resultsTree->proxy()->setFilter(m_searchInput->text().trimmed().toCaseFolded(), m_typeFilter->currentData().toString());
    m_resultsTree->expandAll();
    scheduleResultSummary();
}

void IPScannerDialog::scheduleResultSummary()
{
    // Во время скана итог обновляется в конце: поток результатов не откладывает его бесконечно.
    if (!m_scanInProgress && !m_summaryTimer.isActive())
        m_summaryTimer.start();
}

void IPScannerDialog::refreshResultSummary()
{
    if (m_scanInProgress) {
        m_selectionLabel->setText(QStringLiteral("Результаты обновляются · добавление доступно после завершения"));
        m_importButton->setEnabled(false);
        m_exportButton->setEnabled(false);
        m_clearButton->setEnabled(false);
        return;
    }
    const auto &hosts = m_resultsTree->hosts();
    int selected = 0;
    int shown = 0;
    QSet<QString> types;
    for (QStandardItem *item : hosts) {
        if (item->checkState() == Qt::Checked && item->data(IPScannerTree::ScanStateRole).toString() == QLatin1String("online"))
            ++selected;
        if (m_resultsTree->proxy()->mapFromSource(item->index()).isValid())
            ++shown;
        if (const QStandardItem *kind = item->parent()->child(item->row(), IPScannerTree::ColType); kind && !kind->text().isEmpty())
            types.insert(kind->text());
    }
    QSet<QString> current;
    for (int i = 1; i < m_typeFilter->count(); ++i)
        current.insert(m_typeFilter->itemData(i).toString());
    if (types != current) {
        const QString previous = m_typeFilter->currentData().toString();
        {
            const QSignalBlocker blocker(m_typeFilter);
            m_typeFilter->clear();
            m_typeFilter->addItem(QStringLiteral("Все типы"), QString());
            QStringList sorted(types.begin(), types.end());
            std::sort(sorted.begin(), sorted.end());
            for (const QString &kind : sorted)
                m_typeFilter->addItem(kind, kind);
            m_typeFilter->setCurrentIndex(std::max(0, m_typeFilter->findData(previous)));
        }
        if (m_typeFilter->currentData().toString() != m_resultsTree->proxy()->deviceType)
            filterResults();
    }
    m_selectionLabel->setText(
        QStringLiteral("Показано: %1 из %2 · Отмечено к добавлению: %3").arg(shown).arg(hosts.size()).arg(selected));
    m_importButton->setText(QStringLiteral("Добавить отмеченные · %1").arg(selected));
    m_importButton->setEnabled(selected > 0 && !m_scanInProgress);
    m_clearButton->setEnabled(!hosts.isEmpty() && !m_scanInProgress);
    m_exportButton->setEnabled(shown > 0);
}

void IPScannerDialog::markResults(bool checked)
{
    IPScannerTree *tree = m_resultsTree;
    {
        const QSignalBlocker blocker(tree->sourceModel());
        const Qt::CheckState state = checked ? Qt::Checked : Qt::Unchecked;
        for (QStandardItem *item : tree->hosts()) {
            // «Отметить все» - только доступные хосты под текущим фильтром.
            if (checked && (item->data(IPScannerTree::ScanStateRole).toString() != QLatin1String("online") ||
                            !tree->proxy()->mapFromSource(item->index()).isValid()))
                continue;
            item->setData(static_cast<int>(state), IPScannerTree::LastCheckRole);
            item->setCheckState(state);
        }
        for (QStandardItem *folder : tree->folders())
            if (folder->rowCount())
                tree->updateParentCheckState(folder->child(0));
    }
    tree->viewport()->update();
    refreshResultSummary();
}

void IPScannerDialog::uncheckHosts(const QStringList &ips)
{
    for (const QString &ip : ips)
        if (QStandardItem *item = m_resultsTree->hosts().value(ip))
            item->setCheckState(Qt::Unchecked);
}

// --- Скан ------------------------------------------------------------------------------------

void IPScannerDialog::setInputsEnabled(bool enabled)
{
    for (QWidget *widget : std::initializer_list<QWidget *>{
             m_ipInput, m_radio1, m_radio2, m_radio3, m_checkUdpProbes, m_portCombo, m_editPortsButton, m_importButton,
             m_checkResolveNames, m_checkResolveMac, m_checkResolveType, m_checkUsePortSignatures, m_threadsSlider,
             m_pingBackendCombo, m_pingTimeoutSlider})
        widget->setEnabled(enabled);
    if (enabled) {
        m_checkUsePortSignatures->setEnabled(m_checkResolveType->isChecked());
        radioGroupClicked();
    }
    if (m_checkStreams) {
        m_checkStreams->setEnabled(enabled);
        m_streamCredential->setEnabled(enabled && m_checkStreams->isChecked());
    }
    m_clearButton->setEnabled(enabled && !m_resultsTree->hosts().isEmpty());
}

void IPScannerDialog::onScanButtonClicked()
{
    if (m_scanInProgress || m_starting)
        cancelScan();
    else
        startScan();
}

void IPScannerDialog::failStart()
{
    m_starting = false;
    m_cancelAfterStart = false;
    m_pendingEvents.clear();
}

void IPScannerDialog::startScan()
{
    if (m_scanInProgress || m_starting)
        return;
    m_starting = true;
    m_scanId.clear();
    m_pendingEvents.clear();
    // Другой скан ядра (например, из второго окна) - отказ до записи настроек.
    m_connection->get(QStringLiteral("/scanner/scans/current"), this, [this](const ApiResult &current) {
        if (current.ok && current.object().value(QStringLiteral("scan")).isObject()) {
            failStart();
            QMessageBox::warning(this, QStringLiteral("Сканирование"), QStringLiteral("Другой скан ещё выполняется."));
            return;
        }
        const bool anyPort = std::any_of(m_ports.begin(), m_ports.end(), [](const auto &pair) { return pair.second; });
        if (!m_radio1->isChecked() && !anyPort) {
            failStart();
            QMessageBox::warning(this, QStringLiteral("Сканирование"), QStringLiteral("Выберите хотя бы один порт."));
            return;
        }
        m_connection->request(QByteArrayLiteral("GET"), QStringLiteral("/scanner/range"), QJsonValue(),
                              {{QStringLiteral("text"), m_ipInput->text()}}, this, [this](const ApiResult &range) {
                                  if (!range.ok) {
                                      failStart();
                                      QMessageBox::warning(this, QStringLiteral("Диапазон сканирования"), range.message);
                                      return;
                                  }
                                  saveAndStart(range.object().value(QStringLiteral("count")).toInt());
                              });
    });
}

QJsonArray IPScannerDialog::portsJson() const
{
    QJsonArray ports;
    for (const auto &[port, enabled] : m_ports)
        ports.append(QJsonArray{port, enabled});
    return ports;
}

void IPScannerDialog::saveAndStart(int total)
{
    // Весь выбранный снимок настроек записывается одной операцией перед запуском.
    QHeaderView *header = m_resultsTree->header();
    const QJsonObject settings{
        {QStringLiteral("ports"), portsJson()},
        {QStringLiteral("thread_count"), m_threadsSlider->value()},
        {QStringLiteral("ping_timeout_ms"), m_pingTimeoutMs},
        {QStringLiteral("ping_backend"), m_preferredPingBackend},
    };
    ClientSettings().setValues({{QStringLiteral("scanner_sort_column"), header->sortIndicatorSection()},
                                {QStringLiteral("scanner_sort_order"), header->sortIndicatorOrder() == Qt::AscendingOrder ? 0 : 1}});
    if (m_checkStreams)
        ClientSettings().setValue(QStringLiteral("scanner_find_streams"), m_checkStreams->isChecked());
    m_connection->request(QByteArrayLiteral("PUT"), QStringLiteral("/scanner/settings"), settings, {}, this,
                          [this, total](const ApiResult &saved) {
        if (!saved.ok) {
            failStart();
            QMessageBox::critical(this, QStringLiteral("Настройки сканера"), saved.message);
            return;
        }
        const QJsonObject body = scanRequest();
        m_streamsRequested = body.value(QStringLiteral("streams")).toBool();
        m_streamCredentialIid = body.value(QStringLiteral("stream_credential_iid")).toString();
        m_connection->request(QByteArrayLiteral("POST"), QStringLiteral("/scanner/scans"), body, {}, this,
                              [this, total](const ApiResult &started) {
                                  if (!started.ok) {
                                      failStart();
                                      QMessageBox::warning(this, QStringLiteral("Сканирование"), started.message);
                                      return;
                                  }
                                  const QJsonObject data = started.object();
                                  onScanStarted(data.value(QStringLiteral("scan_id")).toString(),
                                                data.value(QStringLiteral("total")).toInt(total));
                              });
    });
}

QJsonObject IPScannerDialog::scanRequest() const
{
    const QString mode = m_radio1->isChecked() ? QStringLiteral("icmp")
                         : m_radio2->isChecked() ? QStringLiteral("tcp")
                                                 : QStringLiteral("combined");
    QJsonObject body{
        {QStringLiteral("range"), m_ipInput->text()},
        {QStringLiteral("mode"), mode},
        {QStringLiteral("resolve_names"), m_checkResolveNames->isChecked()},
        {QStringLiteral("resolve_mac"), m_checkResolveMac->isChecked()},
        {QStringLiteral("classify"), m_checkResolveType->isChecked()},
        {QStringLiteral("port_signatures"), m_checkUsePortSignatures->isChecked()},
        {QStringLiteral("udp_probes"), m_checkUdpProbes->isChecked()},
        {QStringLiteral("threads"), m_threadsSlider->value()},
        {QStringLiteral("ping_timeout_ms"), m_pingTimeoutMs},
        {QStringLiteral("ping_backend"), m_pingBackendCombo->currentData().toString()},
        {QStringLiteral("ports"), portsJson()},
    };
    if (streamsEnabled()) {
        body.insert(QStringLiteral("streams"), true);
        body.insert(QStringLiteral("stream_credential_iid"), m_streamCredential->currentIid());
    }
    return body;
}

void IPScannerDialog::onScanStarted(const QString &scanId, int total)
{
    m_starting = false;
    m_closingAfterAbort = false;
    m_clearPending = false;
    m_cancelRequested = false;
    m_outcome = QStringLiteral("running");
    m_scanError.clear();
    m_resultLimitReached = false;
    m_totalHosts = total;
    m_hostsScanned = 0;
    m_found = 0;
    m_streams = 0;
    m_scanId = scanId;
    m_scanInProgress = true;
    if (m_streamsRequested)
        m_resultsTree->clearStreams();

    // Прежние результаты остаются, но не добавляются, пока не проверены заново.
    for (QStandardItem *item : m_resultsTree->hosts()) {
        item->setData(QStringLiteral("unverified"), IPScannerTree::ScanStateRole);
        item->setToolTip(QStringLiteral("Не проверен в текущем скане"));
        if (QStandardItem *status = item->parent()->child(item->row(), IPScannerTree::ColState)) {
            status->setText(QStringLiteral("Не проверен в этом скане"));
            status->setData(status->text().toCaseFolded(), IPScannerTree::SortRole);
        }
    }
    m_scanButton->setText(QStringLiteral("Отменить"));
    m_scanButton->setEnabled(true);
    m_motionTracker->show();
    m_motionTracker->start();
    setInputsEnabled(false);
    refreshResultSummary();
    m_progressBar->setVisible(true);
    m_progressBar->setRange(0, std::max(1, m_totalHosts));
    m_progressBar->setValue(0);
    m_phaseOrder = {QStringLiteral("ping")};
    if (m_checkResolveNames->isChecked())
        m_phaseOrder.append(QStringLiteral("names"));
    if (m_checkResolveType->isChecked() && m_checkUsePortSignatures->isChecked())
        m_phaseOrder.append(QStringLiteral("ports"));
    m_phaseOrder.append(QStringLiteral("finish"));
    if (m_streamsRequested)
        m_phaseOrder.append(QStringLiteral("streams"));
    m_statusLabel->setText(QStringLiteral("%1: 0/%2 · Найдено: 0")
                               .arg(m_radio1->isChecked() ? QStringLiteral("Пинг") : QStringLiteral("Порты"))
                               .arg(m_totalHosts));

    // События, пришедшие раньше ответа на запуск.
    const auto pending = std::exchange(m_pendingEvents, {});
    if (std::exchange(m_cancelAfterStart, false))
        cancelScan();
    for (const auto &[type, data] : pending)
        if (data.value(QStringLiteral("scan_id")).toString() == m_scanId)
            dispatch(type, data);
}

void IPScannerDialog::handleEvent(const QString &type, const QJsonObject &data)
{
    if (!type.startsWith(QLatin1String("scan.")))
        return;
    if (data.value(QStringLiteral("client_id")).toString() != m_connection->clientId())
        return;
    if (m_starting && m_scanId.isEmpty()) {
        m_pendingEvents.append({type, data});
        return;
    }
    if (m_scanId.isEmpty() || data.value(QStringLiteral("scan_id")).toString() != m_scanId)
        return;
    dispatch(type, data);
}

void IPScannerDialog::dispatch(const QString &type, const QJsonObject &data)
{
    if (type == QLatin1String("scan.results"))
        onResults(data.value(QStringLiteral("items")).toArray());
    else if (type == QLatin1String("scan.streams"))
        onStreams(data.value(QStringLiteral("items")).toArray());
    else if (type == QLatin1String("scan.phase"))
        onPhase(data.value(QStringLiteral("name")).toString(), data.value(QStringLiteral("done")).toInt(),
                data.value(QStringLiteral("total")).toInt(), data.value(QStringLiteral("found")).toInt());
    else if (type == QLatin1String("scan.finished"))
        onFinished(data);
}

void IPScannerDialog::onResults(const QJsonArray &items)
{
    if (!acceptScanEvent())
        return;
    m_resultsTree->setUpdatesEnabled(false);
    for (const QJsonValue &value : items) {
        const ScanHostResult result = ScanHostResult::fromJson(value.toObject());
        updateResults(result);
        if (result.online)
            m_motionTracker->addContact(result.host);
        QStandardItem *item = m_resultsTree->hosts().value(result.host);
        if (item && !result.probes.isEmpty()) {
            QStringList lines;
            for (const auto &[probe, state] : result.probes)
                lines.append(QStringLiteral("%1: %2").arg(probe, probeLabel(state)));
            if (QStandardItem *ports = item->parent()->child(item->row(), IPScannerTree::ColPorts))
                ports->setToolTip(lines.join(QLatin1Char('\n')));
        }
    }
    m_resultsTree->setUpdatesEnabled(true);
}

void IPScannerDialog::updateResults(const ScanHostResult &result)
{
    if (!acceptScanEvent())
        return;
    const auto &hosts = m_resultsTree->hosts();
    if (!result.online && !hosts.contains(result.host))
        return;
    if (!hosts.contains(result.host) && hosts.size() >= MaxScanAddresses) {
        m_resultLimitReached = true;
        return;
    }
    const QString subnet = scannerSubnetFor(m_ipInput->text(), result.host);
    QStandardItem *existing = hosts.value(result.host);
    QStandardItem *folder = existing ? existing->parent() : m_resultsTree->folders().value(subnet);
    if (!folder)
        folder = m_resultsTree->addFolder(subnet);
    m_resultsTree->updateDevice(folder, result);
}

void IPScannerDialog::onPhase(const QString &name, int done, int total, int found)
{
    // У каждого этапа своя шкала с нуля; после отмены этапы не показываются.
    if (!acceptScanEvent() || m_cancelRequested)
        return;
    // У этапа видеопотоков счётчик свой: найденных хостов он не меняет.
    if (name == QLatin1String("streams"))
        m_streams = found;
    else
        m_found = found;
    m_motionTracker->setCount(m_found);
    m_progressBar->setMaximum(std::max(1, total));
    m_progressBar->setValue(std::clamp(done, 0, std::max(0, total)));
    QString text;
    if (name == QLatin1String("ping")) {
        m_hostsScanned = done;
        text = QStringLiteral("%1: %2/%3 · Найдено: %4")
                   .arg(m_radio1->isChecked() ? QStringLiteral("Пинг") : QStringLiteral("Порты"))
                   .arg(done)
                   .arg(total)
                   .arg(found);
    } else if (name == QLatin1String("tcp_discovery")) {
        text = QStringLiteral("TCP после ICMP: %1/%2 · Найдено: %3").arg(done).arg(total).arg(found);
    } else if (name == QLatin1String("names")) {
        text = QStringLiteral("Имена: %1/%2 · Найдено: %3").arg(done).arg(total).arg(found);
    } else if (name == QLatin1String("ports")) {
        text = QStringLiteral("Пробы: %1/%2 · Найдено: %3").arg(done).arg(total).arg(found);
    } else if (name == QLatin1String("finish")) {
        text = QStringLiteral("Анализ: %1/%2 · Найдено: %3").arg(done).arg(total).arg(found);
    } else if (name == QLatin1String("streams")) {
        text = QStringLiteral("Видеопотоки: %1/%2 · Найдено потоков: %3").arg(done).arg(total).arg(found);
    }
    if (!text.isEmpty())
        m_statusLabel->setText(text);
    const QString phase = name == QLatin1String("tcp_discovery") ? QStringLiteral("ping") : name;
    if (const qsizetype index = m_phaseOrder.indexOf(phase); index >= 0)
        m_statusLabel->setText(
            QStringLiteral("Этап %1 из %2 · %3").arg(index + 1).arg(m_phaseOrder.size()).arg(m_statusLabel->text()));
}

void IPScannerDialog::onFinished(const QJsonObject &data)
{
    m_outcome = data.value(QStringLiteral("status")).toString(QStringLiteral("success"));
    m_scanError = data.value(QStringLiteral("error")).toString();
    QStringList diagnostics;
    for (const QJsonValue &value : data.value(QStringLiteral("diagnostics")).toArray()) {
        const QJsonArray pair = value.toArray();
        diagnostics.append(QStringLiteral("%1: %2").arg(pair.at(0).toString()).arg(pair.at(1).toInt()));
    }
    m_statusLabel->setToolTip(diagnostics.join(QLatin1Char('\n')));
    // Итоговые счётчики ядра: промежуточные события этапов могли не дойти.
    if (!m_cancelRequested) {
        if (data.contains(QStringLiteral("scanned")))
            m_hostsScanned = data.value(QStringLiteral("scanned")).toInt();
        if (data.contains(QStringLiteral("found")))
            m_found = data.value(QStringLiteral("found")).toInt();
        if (data.contains(QStringLiteral("streams")))
            m_streams = data.value(QStringLiteral("streams")).toInt();
    }
    finishScanUi();
}

void IPScannerDialog::updateStatusLabel()
{
    m_statusLabel->setText(QStringLiteral("Сканировано: %1/%2 · %3").arg(m_hostsScanned).arg(m_totalHosts).arg(foundText()));
}

void IPScannerDialog::finishScanUi()
{
    m_scanInProgress = false;
    m_starting = false;
    m_motionTracker->stop();
    m_motionTracker->hide();
    m_motionTracker->setCount(m_found);
    m_progressBar->setVisible(false);
    m_scanButton->setText(QStringLiteral("Сканировать"));
    setInputsEnabled(true);
    filterResults();
    refreshResultSummary();
    updateStatusLabel();
    if (m_outcome == QLatin1String("success"))
        m_statusLabel->setText(
            QStringLiteral("Готово · Сканировано: %1/%2 · %3").arg(m_hostsScanned).arg(m_totalHosts).arg(foundText()));
    else if (m_outcome == QLatin1String("cancelled"))
        m_statusLabel->setText(
            QStringLiteral("Отменено · Сканировано: %1/%2 · %3").arg(m_hostsScanned).arg(m_totalHosts).arg(foundText()));
    else if (m_outcome == QLatin1String("error"))
        m_statusLabel->setText(QStringLiteral("Ошибка сканирования: %1").arg(m_scanError));
    if (m_resultLimitReached)
        m_statusLabel->setText(m_statusLabel->text() +
                               QStringLiteral(" · Лимит списка: %1. Очистите результаты.").arg(MaxScanAddresses));
    if (m_clearPending) {
        m_clearPending = false;
        clearResults();
    }
    // Новые хосты добавлялись в конец: итог под текущую сортировку.
    const QHeaderView *header = m_resultsTree->header();
    if (header->sortIndicatorSection() >= 0)
        m_resultsTree->sortRecursive(header->sortIndicatorSection(), header->sortIndicatorOrder());
    emit scanFinished();
    if (m_closingAfterAbort) {
        m_closingAfterAbort = false;
        close();
    }
}

void IPScannerDialog::cancelScan()
{
    if (m_starting && m_scanId.isEmpty()) {
        m_cancelAfterStart = true;
        return;
    }
    if (!m_scanInProgress || m_scanId.isEmpty())
        return;
    m_cancelRequested = true;
    m_connection->request(QByteArrayLiteral("POST"), QStringLiteral("/scanner/scans/%1/cancel").arg(m_scanId), QJsonValue(), {},
                          this, [](const ApiResult &) {});
    m_statusLabel->setText(QStringLiteral("Отмена · ожидание завершения сетевых операций…"));
}

void IPScannerDialog::connectionLost()
{
    // Ядро отменяет скан отключившегося клиента; окно завершает его у себя.
    if (m_starting && !m_scanInProgress)
        failStart();
    if (m_scanInProgress) {
        m_outcome = QStringLiteral("error");
        m_scanError = QStringLiteral("нет связи с ядром");
        finishScanUi();
    }
}

void IPScannerDialog::clearResults()
{
    if (isBusy()) {
        m_clearPending = true;
        cancelScan();
        m_statusLabel->setText(QStringLiteral("Отмена сканирования перед очисткой…"));
        return;
    }
    m_resultsTree->clearTree();
    m_motionTracker->reset();
    filterResults();
    refreshResultSummary();
    m_hostsScanned = 0;
    m_found = 0;
    m_streams = 0;
    updateStatusLabel();
    m_statusLabel->setText(QStringLiteral("Результаты очищены"));
}

void IPScannerDialog::simulateScan(const QJsonArray &items, int total, int scanned, int found, const QJsonArray &streams)
{
    m_streamsRequested = streamsEnabled();
    m_streamCredentialIid = m_streamsRequested ? m_streamCredential->currentIid() : QString();
    onScanStarted(QStringLiteral("local"), total);
    onResults(items);
    onStreams(streams);
    for (const QJsonValue &value : streams)
        m_streams += value.toObject().value(QStringLiteral("status")).toString() == QLatin1String("found");
    m_hostsScanned = scanned;
    m_found = found;
    m_outcome = QStringLiteral("success");
    finishScanUi();
}

// --- Закрытие --------------------------------------------------------------------------------

void IPScannerDialog::reject()
{
    // Escape и системное закрытие идут через closeEvent.
    close();
}

void IPScannerDialog::closeEvent(QCloseEvent *event)
{
    if (isBusy()) {
        if (!m_closingAfterAbort) {
            const auto answer = QMessageBox::question(this, QStringLiteral("Сканирование"),
                                                      QStringLiteral("Сканирование ещё идёт. Прервать и закрыть?"),
                                                      QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
            if (answer != QMessageBox::Yes) {
                event->ignore();
                return;
            }
            m_closingAfterAbort = true;
            cancelScan();
        } else if (m_scanInProgress) {
            // Повторное закрытие: итога отмены нет, окно его больше не ждёт.
            m_closingAfterAbort = false;
            m_scanId.clear();
            m_outcome = QStringLiteral("cancelled");
            finishScanUi();
            event->accept();
            return;
        }
        // Окно закроется по завершении скана в ядре.
        event->ignore();
        return;
    }
    event->accept();
}

// --- Экспорт и импорт ------------------------------------------------------------------------

void IPScannerDialog::exportResults()
{
    if (m_scanInProgress)
        return;
    const ScannerSortProxyModel *model = m_resultsTree->proxy();
    bool any = false;
    for (int folderRow = 0; folderRow < model->rowCount() && !any; ++folderRow)
        any = model->rowCount(model->index(folderRow, 0)) > 0;
    if (!any)
        return;
    QString path = QFileDialog::getSaveFileName(this, QStringLiteral("Экспорт результатов сканирования"),
                                                QStringLiteral("scan-results.csv"), QStringLiteral("CSV (*.csv)"));
    if (path.isEmpty())
        return;
    if (!path.toLower().endsWith(QLatin1String(".csv")))
        path += QStringLiteral(".csv");
    exportResultsTo(path);
}

void IPScannerDialog::exportResultsTo(const QString &path)
{
    // Все строки текущего фильтра в порядке сортировки, включая скрытые колонки.
    const ScannerSortProxyModel *model = m_resultsTree->proxy();
    QStringList lines;
    QStringList header;
    for (int column = 0; column < model->columnCount(); ++column)
        header.append(csvField(model->headerData(column, Qt::Horizontal).toString()));
    lines.append(header.join(QLatin1Char(';')));
    for (int folderRow = 0; folderRow < model->rowCount(); ++folderRow) {
        const QModelIndex folder = model->index(folderRow, 0);
        for (int row = 0; row < model->rowCount(folder); ++row) {
            QStringList fields;
            for (int column = 0; column < model->columnCount(); ++column)
                fields.append(csvField(model->index(row, column, folder).data().toString()));
            lines.append(fields.join(QLatin1Char(';')));
        }
    }
    const QByteArray payload = QByteArrayLiteral("\xEF\xBB\xBF") + (lines.join(QStringLiteral("\r\n")) + QStringLiteral("\r\n")).toUtf8();
    QSaveFile output(path);
    if (!output.open(QIODevice::WriteOnly)) {
        QMessageBox::critical(this, QStringLiteral("Экспорт"), output.errorString());
        return;
    }
    if (output.write(payload) != payload.size()) {
        const QString error = output.errorString();
        output.cancelWriting();
        QMessageBox::critical(this, QStringLiteral("Экспорт"), error);
        return;
    }
    if (!output.commit())
        QMessageBox::critical(this, QStringLiteral("Экспорт"), output.errorString());
}

void IPScannerDialog::exportScannedDevices()
{
    if (m_scanInProgress)
        return;
    const QList<QJsonObject> devices = m_resultsTree->checkedDevices();
    if (devices.isEmpty()) {
        QMessageBox::warning(this, QStringLiteral("Сканирование"), QStringLiteral("Не выбраны хосты для добавления."));
        return;
    }
    // Папку назначения определяет главное окно.
    emit devicesExported(devices);
}

void IPScannerDialog::openPortsEditor()
{
    PortsEditorDialog dialog(m_ports, this);
    if (dialog.exec() == QDialog::Accepted) {
        m_ports = dialog.ports();
        rebuildPortCombo();
    }
}

void IPScannerDialog::radioGroupClicked()
{
    const int id = m_radioGroup->checkedId();
    m_portCombo->setEnabled(id == 2 || id == 3);
    m_editPortsButton->setEnabled(id == 2 || id == 3);
    const bool icmp = (id == 1 || id == 3) && !m_scanInProgress;
    m_pingBackendCombo->setEnabled(icmp);
    m_pingTimeoutSlider->setEnabled(icmp);
}

} // namespace dno
