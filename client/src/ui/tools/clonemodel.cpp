#include "ui/tools/clonemodel.h"

#include <QJsonArray>
#include <QLocale>

#include <algorithm>

namespace dno {

namespace {

QString str(const QJsonObject &object, const char *key)
{
    return object.value(QLatin1String(key)).toString();
}

qint64 num(const QJsonObject &object, const char *key, qint64 missing = 0)
{
    const QJsonValue value = object.value(QLatin1String(key));
    return value.isDouble() ? qint64(value.toDouble()) : missing;
}

QStringList strings(const QJsonValue &value)
{
    QStringList out;
    for (const QJsonValue &item : value.toArray()) {
        if (item.isString() && !item.toString().isEmpty())
            out.append(item.toString());
    }
    return out;
}

using Range = QPair<qint64, qint64>;  // начало, конец

QList<Range> subtract(const QList<Range> &ranges, const Range &cut)
{
    QList<Range> out;
    for (const Range &range : ranges) {
        if (cut.second <= range.first || cut.first >= range.second) {
            out.append(range);
            continue;
        }
        if (cut.first > range.first)
            out.append({range.first, cut.first});
        if (cut.second < range.second)
            out.append({cut.second, range.second});
    }
    return out;
}

QString partitionTip(const ClonePartition &part)
{
    QStringList lines{part.path};
    if (!part.fstype.isEmpty())
        lines.append(QStringLiteral("ФС: %1").arg(part.fstype));
    if (!part.label.isEmpty())
        lines.append(QStringLiteral("Метка: %1").arg(part.label));
    lines.append(QStringLiteral("Размер: %1").arg(cloneSizeText(part.size)));
    if (part.used >= 0)
        lines.append(QStringLiteral("Занято: %1").arg(cloneSizeText(part.used)));
    if (!part.mountpoints.isEmpty())
        lines.append(QStringLiteral("Смонтирован: %1").arg(part.mountpoints.join(QStringLiteral(", "))));
    else if (!part.fstabMount.isEmpty())
        lines.append(QStringLiteral("В fstab: %1").arg(part.fstabMount));
    if (!part.sessions.isEmpty())
        lines.append(QStringLiteral("Пользователи: %1").arg(cloneNamesText(part.sessions)));
    if (!part.users.isEmpty())
        lines.append(QStringLiteral("Работают: %1").arg(cloneNamesText(part.users)));
    if (!part.reason.isEmpty())
        lines.append(part.reason);
    return lines.join(QLatin1Char('\n'));
}

// Подпись раздела на полосе: имя, ФС и точка монтирования.
QString partitionText(const ClonePartition &part)
{
    QStringList bits{cloneShortName(part.path)};
    if (part.swap)
        bits.append(QStringLiteral("swap"));
    else if (!part.fstype.isEmpty())
        bits.append(part.fstype);
    const QString mount = part.mountpoints.isEmpty() ? part.fstabMount : part.mountpoints.first();
    if (!mount.isEmpty())
        bits.append(mount);
    return bits.join(QLatin1Char(' '));
}

PartitionSegment partitionSegment(const ClonePartition &part)
{
    PartitionSegment segment;
    segment.key = part.key;
    segment.fstype = part.swap ? QStringLiteral("swap") : part.fstype;
    segment.start = part.start;
    segment.size = part.size;
    segment.used = part.used;
    segment.text = partitionText(part);
    segment.toolTip = partitionTip(part);
    return segment;
}

PartitionSegment freeSegment(qint64 start, qint64 size, PartitionSegment::Kind kind = PartitionSegment::Free)
{
    PartitionSegment segment;
    segment.kind = kind;
    segment.start = start;
    segment.size = size;
    segment.text = kind == PartitionSegment::Released ? QStringLiteral("освободится") : QStringLiteral("свободно");
    segment.toolTip = (kind == PartitionSegment::Released ? QStringLiteral("Освободится после сжатия: %1")
                                                         : QStringLiteral("Свободно: %1"))
                          .arg(cloneSizeText(size));
    return segment;
}

QString diskTitle(const CloneDisk &disk)
{
    QStringList parts{disk.path, cloneSizeText(disk.size)};
    if (disk.table == QLatin1String("gpt"))
        parts.append(QStringLiteral("GPT"));
    else if (disk.table == QLatin1String("dos"))
        parts.append(QStringLiteral("MBR"));
    else if (disk.newTable)
        parts.append(QStringLiteral("без таблицы разделов"));
    if (!disk.model.isEmpty())
        parts.append(disk.model);
    QString title = parts.join(QStringLiteral(", "));
    if (!disk.usable && !disk.reason.isEmpty())
        title += QStringLiteral(" - %1").arg(disk.reason);
    return title;
}

} // namespace

const ClonePartition *CloneInspect::partition(const QString &key) const
{
    for (const CloneDisk &disk : disks) {
        for (const ClonePartition &part : disk.partitions) {
            if (part.key == key)
                return &part;
        }
    }
    return nullptr;
}

qint64 CloneInspect::freeBytes() const
{
    qint64 total = 0;
    for (const CloneDisk &disk : disks) {
        if (!disk.usable)
            continue;
        for (const auto &region : disk.free)
            total += region.second;
    }
    return total;
}

bool ClonePlanRow::active() const
{
    return action == QLatin1String("replace") || action == QLatin1String("free") || action == QLatin1String("shrink")
           || action == QLatin1String("merge");
}

const ClonePlanTarget *ClonePlan::target(const QString &iid) const
{
    for (const ClonePlanTarget &item : targets) {
        if (item.iid == iid)
            return &item;
    }
    return nullptr;
}

CloneInspect parseCloneInspect(const QJsonObject &data)
{
    CloneInspect inspect;
    inspect.valid = data.value(QStringLiteral("disks")).isArray();
    inspect.hostname = str(data, "hostname");
    inspect.warnings = strings(data.value(QStringLiteral("warnings")));
    for (const QJsonValue &diskValue : data.value(QStringLiteral("disks")).toArray()) {
        const QJsonObject object = diskValue.toObject();
        CloneDisk disk;
        disk.path = str(object, "path");
        disk.model = str(object, "model");
        disk.table = str(object, "table");
        disk.reason = str(object, "reason");
        disk.size = num(object, "size");
        disk.usable = object.value(QStringLiteral("usable")).toBool(true);
        disk.newTable = object.value(QStringLiteral("new_table")).toBool();
        disk.whole = object.value(QStringLiteral("whole")).toBool();
        for (const QJsonValue &regionValue : object.value(QStringLiteral("free")).toArray()) {
            const QJsonObject region = regionValue.toObject();
            disk.free.append({num(region, "start"), num(region, "size")});
        }
        for (const QJsonValue &partValue : object.value(QStringLiteral("partitions")).toArray()) {
            const QJsonObject p = partValue.toObject();
            ClonePartition part;
            part.path = str(p, "path");
            part.key = str(p, "key").isEmpty() ? part.path : str(p, "key");
            part.fstype = str(p, "fstype");
            part.label = str(p, "label");
            part.partlabel = str(p, "partlabel");
            part.method = str(p, "method");
            part.reason = str(p, "reason");
            part.role = str(p, "role");
            part.fstabMount = str(p, "fstab_mount");
            part.mountpoints = strings(p.value(QStringLiteral("mountpoints")));
            part.warnings = strings(p.value(QStringLiteral("warnings")));
            part.users = strings(p.value(QStringLiteral("users")));
            part.sessions = strings(p.value(QStringLiteral("sessions")));
            part.start = num(p, "start");
            part.size = num(p, "size");
            part.used = num(p, "used", -1);
            part.number = int(num(p, "number"));
            part.available = p.value(QStringLiteral("available")).toBool();
            part.swap = p.value(QStringLiteral("swap")).toBool();
            part.system = p.value(QStringLiteral("system")).toBool();
            part.extended = p.value(QStringLiteral("extended")).toBool();
            part.logical = p.value(QStringLiteral("logical")).toBool();
            disk.partitions.append(part);
        }
        inspect.disks.append(disk);
    }
    return inspect;
}

ClonePlan parseClonePlan(const QJsonObject &data)
{
    ClonePlan plan;
    plan.hash = str(data, "plan_hash");
    for (const QJsonValue &targetValue : data.value(QStringLiteral("targets")).toArray()) {
        const QJsonObject object = targetValue.toObject();
        ClonePlanTarget target;
        target.iid = str(object, "iid");
        target.reason = str(object, "reason");
        target.okRows = int(num(object, "ok_rows"));
        const QJsonObject whole = object.value(QStringLiteral("disk")).toObject();
        target.wholeDisk = str(whole, "target");
        target.diskRemove = strings(whole.value(QStringLiteral("remove")));
        target.diskWarnings = strings(whole.value(QStringLiteral("warnings")));
        target.diskRecovery = whole.value(QStringLiteral("recovery")).toBool();
        for (const QJsonValue &rowValue : object.value(QStringLiteral("rows")).toArray()) {
            const QJsonObject r = rowValue.toObject();
            ClonePlanRow row;
            row.key = str(r, "key");
            row.kind = str(r, "kind");
            row.fstype = str(r, "fstype");
            row.label = str(r, "label");
            row.action = str(r, "action");
            row.choice = str(r, "choice");
            row.device = str(r, "device");
            row.disk = str(r, "disk");
            row.mount = str(r, "mount");
            row.targetMount = str(r, "target_mount");
            row.targetFstype = str(r, "target_fstype");
            row.reason = str(r, "reason");
            row.shrink = str(r, "shrink");
            row.shrinkUnmount = strings(r.value(QStringLiteral("shrink_unmount")));
            row.image = r.value(QStringLiteral("image")).toBool();
            row.warnings = strings(r.value(QStringLiteral("warnings")));
            row.minSize = num(r, "min_size");
            row.desired = num(r, "desired");
            row.start = num(r, "start");
            row.size = num(r, "size");
            row.shrinkTo = num(r, "shrink_to");
            row.swap = r.value(QStringLiteral("swap")).toBool();
            row.newTable = r.value(QStringLiteral("new_table")).toBool();
            for (const QJsonValue &choiceValue : r.value(QStringLiteral("choices")).toArray()) {
                const QJsonObject c = choiceValue.toObject();
                row.choices.append({str(c, "value"), str(c, "text"), str(c, "reason"), str(c, "stage"),
                                    c.value(QStringLiteral("enabled")).toBool(true)});
            }
            target.rows.append(row);
        }
        plan.targets.append(target);
    }
    return plan;
}

QString cloneSizeText(qint64 bytes)
{
    if (bytes < 0)
        return {};
    return QLocale().formattedDataSize(bytes, 1, QLocale::DataSizeTraditionalFormat);
}

QString cloneMethodText(const QString &method)
{
    if (method == QLatin1String("snapshot"))
        return QStringLiteral("Снимок btrfs");
    if (method == QLatin1String("live"))
        return QStringLiteral("Вживую (раздел на записи)");
    if (method == QLatin1String("mounted-ro"))
        return QStringLiteral("Смонтирован для чтения");
    if (method == QLatin1String("ro-mount"))
        return QStringLiteral("Монтирование для чтения");
    if (method == QLatin1String("image"))
        return QStringLiteral("Образ раздела целиком");
    if (method == QLatin1String("file"))
        return QStringLiteral("Файлы из образа");
    return method;
}

QString cloneActionText(const ClonePlanRow &row)
{
    if (row.action == QLatin1String("replace"))
        return QStringLiteral("Заменить %1").arg(row.device);
    if (row.action == QLatin1String("free"))
        return QStringLiteral("Создать на %1").arg(row.disk);
    if (row.action == QLatin1String("shrink"))
        return QStringLiteral("Взять у %1").arg(row.shrink);
    if (row.action == QLatin1String("merge"))
        return QStringLiteral("Скопировать файлы в %1").arg(row.device);
    if (row.action == QLatin1String("skip"))
        return QStringLiteral("Не переносить");
    return QStringLiteral("Нет места");
}

QString cloneStateText(const QString &state)
{
    static const QHash<QString, QString> texts{
        {QStringLiteral("queued"), QStringLiteral("В очереди")},
        {QStringLiteral("connecting"), QStringLiteral("Подключение")},
        {QStringLiteral("running"), QStringLiteral("Выполняется")},
        {QStringLiteral("preparing"), QStringLiteral("Подготовка")},
        {QStringLiteral("waiting"), QStringLiteral("Ожидание")},
        {QStringLiteral("transferring"), QStringLiteral("Передача")},
        {QStringLiteral("finishing"), QStringLiteral("Завершение")},
        {QStringLiteral("inspecting"), QStringLiteral("Проверка разметки")},
        {QStringLiteral("finalizing"), QStringLiteral("Завершение")},
        {QStringLiteral("rebooting"), QStringLiteral("Перезагрузка")},
        {QStringLiteral("done"), QStringLiteral("Готово")},
        {QStringLiteral("failed"), QStringLiteral("Ошибка")},
        {QStringLiteral("cancelled"), QStringLiteral("Отменено")},
        {QStringLiteral("skipped"), QStringLiteral("Не переносится")}};
    return texts.value(state, state);
}

QString cloneShortName(const QString &path)
{
    return path.startsWith(QLatin1String("/dev/")) ? path.mid(5) : path;
}

namespace {

// Часть имени файла: без символов, недопустимых в Windows и Linux, без пробелов и повторов дефиса.
QString fileSafe(const QString &text)
{
    QString out;
    for (const QChar ch : text) {
        const bool bad = ch.unicode() < 0x20 || ch.isSpace() || QStringLiteral("\\/:*?\"<>|").contains(ch);
        const QChar next = bad ? QLatin1Char('-') : ch;
        if (next == QLatin1Char('-') && out.endsWith(QLatin1Char('-')))
            continue;
        out += next;
    }
    while (!out.isEmpty() && QStringLiteral("-_.").contains(out.front()))
        out.remove(0, 1);
    while (!out.isEmpty() && QStringLiteral("-_.").contains(out.back()))
        out.chop(1);
    return out;
}

} // namespace

QString cloneImagePartTag(const CloneImagePart &part)
{
    const QString mount = part.mount.trimmed();
    if (mount == QLatin1String("/"))
        return QStringLiteral("root");
    if (mount == QLatin1String("/boot/efi") || mount == QLatin1String("/efi"))
        return QStringLiteral("efi");
    if (!mount.isEmpty() && mount.startsWith(QLatin1Char('/')))
        return fileSafe(mount.section(QLatin1Char('/'), -1, -1));
    if (part.fstype == QLatin1String("swap"))
        return QStringLiteral("swap");
    return fileSafe(part.label.trimmed());
}

QString cloneImageFileName(const QString &host, const QList<CloneImagePart> &parts, const QDateTime &when)
{
    QStringList pieces;
    for (const CloneImagePart &part : parts.mid(0, 3)) {
        const QString device = fileSafe(cloneShortName(part.path));
        const QString tag = cloneImagePartTag(part);
        pieces.append(tag.isEmpty() || tag == device ? device : device + QLatin1Char('-') + tag);
    }
    QString what = pieces.join(QLatin1Char('+'));
    if (parts.size() > 3)
        what += QStringLiteral("+%1").arg(parts.size() - 3);
    QStringList name;
    const QString safeHost = fileSafe(host).left(60);
    name.append(safeHost.isEmpty() ? QStringLiteral("host") : safeHost);
    if (!what.isEmpty())
        name.append(what.left(100));
    name.append(when.toString(QStringLiteral("yyyy-MM-dd_HH-mm")));
    return name.join(QLatin1Char('_')) + QStringLiteral(".dnoimg");
}

QString cloneNamesText(const QStringList &names, int limit)
{
    if (names.size() <= limit)
        return names.join(QStringLiteral(", "));
    return QStringLiteral("%1 и ещё %2").arg(names.mid(0, limit).join(QStringLiteral(", "))).arg(names.size() - limit);
}

QList<PartitionDisk> cloneSourceBars(const CloneInspect &inspect, const QSet<QString> &selected)
{
    QList<PartitionDisk> out;
    for (const CloneDisk &disk : inspect.disks) {
        PartitionDisk bar;
        bar.title = diskTitle(disk);
        bar.size = disk.size;
        for (const ClonePartition &part : disk.partitions) {
            // Расширенный раздел - контейнер: рисуются логические разделы внутри него.
            if (part.extended)
                continue;
            PartitionSegment segment = partitionSegment(part);
            segment.unavailable = !part.available && !part.swap;
            segment.selected = selected.contains(part.key);
            bar.segments.append(segment);
        }
        for (const auto &region : disk.free)
            bar.segments.append(freeSegment(region.first, region.second));
        std::sort(bar.segments.begin(), bar.segments.end(),
                  [](const PartitionSegment &a, const PartitionSegment &b) { return a.start < b.start; });
        out.append(bar);
    }
    return out;
}

QList<PartitionDisk> clonePlanBars(const CloneInspect &inspect, const ClonePlanTarget *plan, const QString &currentKey)
{
    QList<PartitionDisk> out;
    for (const CloneDisk &disk : inspect.disks) {
        PartitionDisk bar;
        bar.title = diskTitle(disk);
        bar.size = disk.size;
        QList<const ClonePlanRow *> created;
        QHash<QString, const ClonePlanRow *> replaced;
        QHash<QString, const ClonePlanRow *> merged;
        QHash<QString, qint64> shrunk;
        if (plan) {
            for (const ClonePlanRow &row : plan->rows) {
                if (!row.active())
                    continue;
                if (row.action == QLatin1String("merge")) {
                    merged.insert(row.device, &row);
                } else if (row.action == QLatin1String("replace")) {
                    replaced.insert(row.device, &row);
                } else if (row.disk == disk.path) {
                    created.append(&row);
                    if (row.action == QLatin1String("shrink"))
                        shrunk.insert(row.shrink, std::min(shrunk.value(row.shrink, row.shrinkTo), row.shrinkTo));
                }
            }
        }
        QList<Range> freeRanges;
        // Диск целиком: прежних разделов после переноса нет, место - весь диск.
        const bool whole = plan && plan->wholeDisk == disk.path;
        if (whole)
            freeRanges.append({qint64(1024 * 1024), disk.size});
        for (const auto &region : disk.free) {
            if (!whole)
                freeRanges.append({region.first, region.first + region.second});
        }
        for (const ClonePartition &part : disk.partitions) {
            if (part.extended || whole)
                continue;
            PartitionSegment segment = partitionSegment(part);
            if (const ClonePlanRow *row = replaced.value(part.path)) {
                segment.replaced = true;
                segment.used = -1;
                segment.fstype = row->swap ? QStringLiteral("swap") : row->fstype;
                segment.text = QStringLiteral("%1 <- %2").arg(cloneShortName(part.path), cloneShortName(row->key));
                if (!row->targetMount.isEmpty())
                    segment.text += QStringLiteral(" ") + row->targetMount;
                segment.toolTip = QStringLiteral("%1\nБудет заменён разделом %2%3: прежние данные уничтожаются")
                                      .arg(part.path, row->key, row->image ? QStringLiteral(" (образом)") : QString());
                for (const QString &warning : row->warnings)
                    segment.toolTip += QLatin1Char('\n') + warning;
                segment.selected = row->key == currentKey;
            }
            if (const ClonePlanRow *row = merged.value(part.path)) {
                segment.text = QStringLiteral("%1 + %2").arg(cloneShortName(part.path), cloneShortName(row->key));
                segment.toolTip += QStringLiteral("\nСюда скопируются файлы %1: раздел не очищается").arg(row->key);
                for (const QString &warning : row->warnings)
                    segment.toolTip += QLatin1Char('\n') + warning;
                segment.selected = row->key == currentKey;
            }
            if (shrunk.contains(part.path)) {
                const qint64 newSize = shrunk.value(part.path);
                freeRanges.append({part.start + newSize, part.start + part.size});
                segment.size = newSize;
                segment.toolTip += QStringLiteral("\nУменьшится до %1").arg(cloneSizeText(newSize));
            }
            bar.segments.append(segment);
        }
        QList<Range> released;
        for (auto it = shrunk.constBegin(); it != shrunk.constEnd(); ++it) {
            for (const ClonePartition &part : disk.partitions) {
                if (part.path == it.key())
                    released.append({part.start + it.value(), part.start + part.size});
            }
        }
        for (const ClonePlanRow *row : std::as_const(created)) {
            PartitionSegment segment;
            segment.kind = PartitionSegment::Created;
            segment.key = row->key;
            segment.fstype = row->swap ? QStringLiteral("swap") : row->fstype;
            segment.start = row->start;
            segment.size = row->size;
            segment.selected = row->key == currentKey;
            segment.text = QStringLiteral("новый <- %1").arg(cloneShortName(row->key));
            if (!row->mount.isEmpty())
                segment.text += QStringLiteral(" ") + row->mount;
            segment.toolTip = QStringLiteral("Новый раздел для %1\nРазмер: %2").arg(row->key, cloneSizeText(row->size));
            if (!row->mount.isEmpty())
                segment.toolTip += QStringLiteral("\nПодключение: %1").arg(row->mount);
            for (const QString &warning : row->warnings)
                segment.toolTip += QLatin1Char('\n') + warning;
            bar.segments.append(segment);
            const Range used{row->start, row->start + row->size};
            freeRanges = subtract(freeRanges, used);
            released = subtract(released, used);
        }
        for (const Range &range : std::as_const(released))
            freeRanges = subtract(freeRanges, range);
        for (const Range &range : std::as_const(freeRanges)) {
            if (range.second - range.first >= 8 * 1024 * 1024)
                bar.segments.append(freeSegment(range.first, range.second - range.first));
        }
        for (const Range &range : std::as_const(released)) {
            if (range.second - range.first >= 8 * 1024 * 1024)
                bar.segments.append(freeSegment(range.first, range.second - range.first, PartitionSegment::Released));
        }
        std::sort(bar.segments.begin(), bar.segments.end(),
                  [](const PartitionSegment &a, const PartitionSegment &b) { return a.start < b.start; });
        out.append(bar);
    }
    return out;
}

QList<PartitionDisk> cloneCurrentBars(const CloneInspect &inspect, const ClonePlanTarget *plan, const QString &currentKey)
{
    QHash<QString, const ClonePlanRow *> replaced;
    QHash<QString, QList<const ClonePlanRow *>> shrunk;
    if (plan) {
        for (const ClonePlanRow &row : plan->rows) {
            if (row.action == QLatin1String("replace") || row.action == QLatin1String("merge"))
                replaced.insert(row.device, &row);
            else if (row.action == QLatin1String("shrink"))
                shrunk[row.shrink].append(&row);
        }
    }
    QList<PartitionDisk> out;
    for (const CloneDisk &disk : inspect.disks) {
        PartitionDisk bar;
        bar.title = diskTitle(disk);
        bar.size = disk.size;
        for (const ClonePartition &part : disk.partitions) {
            if (part.extended)
                continue;
            PartitionSegment segment = partitionSegment(part);
            if (plan && plan->wholeDisk == disk.path) {
                segment.replaced = true;
                segment.toolTip += QStringLiteral("\nДиск переносится целиком: раздел будет удалён");
            }
            if (const ClonePlanRow *row = replaced.value(part.path)) {
                const bool merge = row->action == QLatin1String("merge");
                segment.replaced = !merge;
                segment.selected = row->key == currentKey;
                segment.toolTip += merge ? QStringLiteral("\nСюда скопируются файлы %1").arg(row->key)
                                         : QStringLiteral("\nБудет заменён разделом %1").arg(row->key);
            }
            for (const ClonePlanRow *row : shrunk.value(part.path)) {
                segment.selected = segment.selected || row->key == currentKey;
                segment.toolTip += QStringLiteral("\nУменьшится до %1 ради %2").arg(cloneSizeText(row->shrinkTo), row->key);
                if (!row->shrinkUnmount.isEmpty())
                    segment.toolTip += QStringLiteral(" (отключится от %1 на время сжатия)").arg(row->shrinkUnmount.join(QStringLiteral(", ")));
            }
            bar.segments.append(segment);
        }
        for (const auto &region : disk.free)
            bar.segments.append(freeSegment(region.first, region.second));
        std::sort(bar.segments.begin(), bar.segments.end(),
                  [](const PartitionSegment &a, const PartitionSegment &b) { return a.start < b.start; });
        out.append(bar);
    }
    return out;
}

} // namespace dno
