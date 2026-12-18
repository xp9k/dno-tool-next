#include "ui/tools/restoreimage.h"

#include "core/coreconnection.h"
#include "ui/common/hintlabel.h"
#include "ui/tools/clonemodel.h"
#include "ui/tools/clonewizard.h"

#include <QCheckBox>
#include <QComboBox>
#include <QJsonDocument>
#include <QDialogButtonBox>
#include <QDir>
#include <QDoubleSpinBox>
#include <QHeaderView>
#include <QSignalBlocker>
#include <QTableWidget>
#include <QTimer>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QHash>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QStandardItemModel>
#include <QVBoxLayout>

#include <algorithm>

namespace dno {

namespace {

constexpr qint64 Mib = 1024 * 1024;

QString str(const QJsonObject &object, const char *key)
{
    return object.value(QLatin1String(key)).toString();
}

qint64 num(const QJsonObject &object, const char *key)
{
    return qint64(object.value(QLatin1String(key)).toDouble());
}

const QString titleText = QStringLiteral("Восстановить из образа");

QString tableText(const QString &table)
{
    return table == QLatin1String("gpt") ? QStringLiteral("GPT")
           : table == QLatin1String("dos") ? QStringLiteral("MBR")
                                           : QStringLiteral("без таблицы");
}

constexpr qint64 Gib = 1024 * Mib;

// Имя раздела number на диске хоста (/dev/sda3, /dev/nvme0n1p3).
QString partitionPath(const QString &disk, int number)
{
    const bool digit = !disk.isEmpty() && disk.back().isDigit();
    return disk + (digit ? QStringLiteral("p") : QString()) + QString::number(number);
}

// Действия плана, при которых раздел образа переносится на цель.
bool activeAction(const QString &action)
{
    return action == QLatin1String("replace") || action == QLatin1String("free") || action == QLatin1String("merge");
}

} // namespace

RestoreImageDialog::RestoreImageDialog(CoreConnection *connection, const Target &target, const QString &imageDir,
                                       QWidget *parent)
    : QDialog(parent), m_connection(connection), m_target(target), m_imageDir(imageDir)
{
    setWindowTitle(titleText);
    setMinimumWidth(620);
    setMinimumWidth(760);
    auto *layout = new QVBoxLayout(this);
    auto *form = new QFormLayout;
    m_form = form;
    auto *fileRow = new QHBoxLayout;
    m_path = new QLineEdit;
    m_path->setReadOnly(true);
    m_path->setPlaceholderText(QStringLiteral("Файл образа .dnoimg"));
    auto *browse = new QPushButton(QStringLiteral("Открыть…"));
    fileRow->addWidget(m_path, 1);
    fileRow->addWidget(browse);
    form->addRow(QStringLiteral("Образ:"), fileRow);
    m_mode = new QComboBox;
    m_mode->addItem(QStringLiteral("Раздел образа"), QStringLiteral("partition"));
    m_mode->addItem(QStringLiteral("Весь диск образа (таблица разделов и все разделы)"), QStringLiteral("disk"));
    if (target.wholeDisk) {
        // Выбран диск: раздел восстанавливать некуда.
        if (auto *model = qobject_cast<QStandardItemModel *>(m_mode->model()))
            model->item(0)->setEnabled(false);
        m_mode->setItemData(0, QStringLiteral("Выберите в редакторе раздел или свободное место"), Qt::ToolTipRole);
    }
    m_mode->setItemData(1, QStringLiteral("Все разделы диска %1 удаляются, таблица и разделы создаются как в образе")
                               .arg(target.disk), Qt::ToolTipRole);
    form->addRow(QStringLiteral("Восстановить:"), m_mode);
    m_partition = new QComboBox;
    m_partition->setEnabled(false);
    form->addRow(QStringLiteral("Раздел образа:"), m_partition);
    m_targetText = new QLabel(QStringLiteral("%1: %2").arg(target.host, target.text));
    m_targetText->setWordWrap(true);
    m_targetText->setTextInteractionFlags(Qt::TextSelectableByMouse);
    form->addRow(QStringLiteral("Куда:"), m_targetText);
    m_method = new QComboBox;
    m_method->setEnabled(false);
    form->addRow(QStringLiteral("Способ:"), m_method);
    m_align = new QComboBox;
    m_align->addItem(QStringLiteral("Оставить свободным (разделы как в образе)"), QStringLiteral("keep"));
    m_align->addItem(QStringLiteral("Растянуть последний раздел до конца диска"), QStringLiteral("last"));
    m_align->addItem(QStringLiteral("Распределить между разделами данных пропорционально"), QStringLiteral("spread"));
    m_align->setToolTip(QStringLiteral(
        "Действует, если диск назначения больше диска образа. Растягиваются только разделы, у которых файловая "
        "система создаётся заново; EFI, /boot, подкачка и образы разделов остаются как в образе."));
    form->addRow(QStringLiteral("Лишнее место:"), m_align);
    m_reboot = new QCheckBox(QStringLiteral("Разрешить перезагрузку хоста"));
    m_reboot->setToolTip(QStringLiteral("Занятый раздел, который нельзя отключить на работающей системе (например /var), "
                                        "заменяется с перезагрузкой хоста"));
    form->addRow(QString(), m_reboot);
    layout->addLayout(form);
    // Диск хоста до и после восстановления.
    auto *beforeTitle = new QLabel(QStringLiteral("Сейчас:"));
    m_before = new PartitionBarWidget;
    m_before->setInteractive(false);
    auto *afterTitle = new QLabel(QStringLiteral("После восстановления:"));
    m_after = new PartitionBarWidget;
    m_after->setInteractive(false);
    m_after->setPlaceholder(QStringLiteral("Откройте образ"));
    layout->addWidget(beforeTitle);
    layout->addWidget(m_before);
    layout->addWidget(afterTitle);
    layout->addWidget(m_after);
    // Диск целиком: что и куда восстанавливается, с правкой размеров и выбора разделов.
    auto *tableHead = new QHBoxLayout;
    m_tableTitle = new QLabel(QStringLiteral("Что и куда:"));
    m_resetSizes = new QPushButton(QStringLiteral("Как в образе"));
    m_resetSizes->setToolTip(QStringLiteral("Вернуть размеры разделов и выбор разделов к образу"));
    tableHead->addWidget(m_tableTitle, 1);
    tableHead->addWidget(m_resetSizes);
    layout->addLayout(tableHead);
    m_table = new QTableWidget(0, 5);
    m_table->setHorizontalHeaderLabels({QStringLiteral("Раздел образа"), QStringLiteral("Файловая система"),
                                        QStringLiteral("Станет"), QStringLiteral("Начало"), QStringLiteral("Размер")});
    m_table->horizontalHeaderItem(0)->setToolTip(QStringLiteral("Снятый флажок: раздел создаётся пустым, без данных образа"));
    m_table->horizontalHeaderItem(4)->setToolTip(QStringLiteral(
        "Размер меняется у разделов, файловая система которых создаётся заново: от занятого данными до свободного места "
        "диска. Размер можно менять и краем раздела на полосе «После восстановления»"));
    m_table->verticalHeader()->hide();
    m_table->setSelectionMode(QAbstractItemView::NoSelection);
    m_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_table->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
    m_table->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
    m_table->setMinimumHeight(m_table->verticalHeader()->defaultSectionSize() * 4);
    layout->addWidget(m_table, 1);
    connect(m_table, &QTableWidget::itemChanged, this, &RestoreImageDialog::onLayoutItemChanged);
    m_planTimer = new QTimer(this);
    m_planTimer->setSingleShot(true);
    m_planTimer->setInterval(300);
    connect(m_planTimer, &QTimer::timeout, this, &RestoreImageDialog::requestPlan);
    connect(m_resetSizes, &QPushButton::clicked, this, [this] {
        m_sizes.clear();
        m_skip.clear();
        requestPlan();
    });
    connect(m_after, &PartitionBarWidget::segmentResized, this, [this](const QString &key, qint64, qint64 size) {
        if (m_wholeDisk && !key.isEmpty())
            setPartitionSize(key, size);
    });
    m_hint = new HintLabel(QStringLiteral("Откройте образ, сохранённый клонированием разделов"));
    m_hint->setWordWrap(true);
    m_hint->setTextInteractionFlags(Qt::TextSelectableByMouse);
    layout->addWidget(m_hint);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Cancel);
    m_restore = buttons->addButton(QStringLiteral("Восстановить"), QDialogButtonBox::AcceptRole);
    m_restore->setEnabled(false);
    layout->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::accepted, this, &RestoreImageDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &RestoreImageDialog::reject);
    connect(browse, &QPushButton::clicked, this, [this] { openImage(); });
    connect(m_partition, &QComboBox::currentIndexChanged, this, [this] {
        if (m_syncing)
            return;
        // Другой раздел образа: способ выбирается заново по его плану.
        m_choice.clear();
        requestPlan();
    });
    connect(m_method, &QComboBox::currentIndexChanged, this, [this] {
        if (m_syncing)
            return;
        m_choice = m_method->currentData().toString();
        requestPlan();
    });
    connect(m_reboot, &QCheckBox::toggled, this, [this] { requestPlan(); });
    connect(m_align, &QComboBox::currentIndexChanged, this, [this] {
        // Способ раздачи места - заготовка: размеры вручную сбрасываются.
        m_sizes.clear();
        requestPlan();
    });
    connect(m_mode, &QComboBox::currentIndexChanged, this, [this] {
        if (!m_syncing)
            setWholeDisk(m_mode->currentData().toString() == QLatin1String("disk"));
    });
    setWholeDisk(target.wholeDisk);
}

void RestoreImageDialog::setWholeDisk(bool whole)
{
    m_wholeDisk = whole;
    m_syncing = true;
    m_mode->setCurrentIndex(whole ? 1 : 0);
    m_syncing = false;
    if (auto *label = qobject_cast<QLabel *>(m_form->labelForField(m_partition)))
        label->setText(whole ? QStringLiteral("Диск образа:") : QStringLiteral("Раздел образа:"));
    m_targetText->setText(whole ? QStringLiteral("%1: диск %2 целиком").arg(m_target.host, m_target.disk)
                                : QStringLiteral("%1: %2").arg(m_target.host, m_target.text));
    m_form->setRowVisible(m_method, !whole);
    m_form->setRowVisible(m_reboot, !whole);
    m_form->setRowVisible(m_align, whole);
    m_tableTitle->setVisible(whole);
    m_resetSizes->setVisible(whole);
    m_table->setVisible(whole);
    m_after->setInteractive(whole);
    m_sizes.clear();
    m_skip.clear();
    m_viaRecovery = false;
    m_choice.clear();
    m_disk = {};
    m_plan = {};
    m_row = {};
    fillChoices();
}

void RestoreImageDialog::openImage(const QString &path)
{
    QString file = path;
    if (file.isEmpty()) {
        file = QFileDialog::getOpenFileName(this, QStringLiteral("Открыть образ"),
                                            m_imageDir.isEmpty() ? QDir::homePath() : m_imageDir,
                                            CloneWizardDialog::imageFileFilter());
        if (file.isEmpty())
            return;
        file = QDir::toNativeSeparators(file);
    }
    m_hint->setText(QStringLiteral("Открытие образа…"));
    m_connection->request("POST", QStringLiteral("/clone/images/open"), QJsonObject{{QStringLiteral("path"), file}}, {},
                          this, [this, file](const ApiResult &result) {
                              if (!result.ok) {
                                  setNotReady(QStringLiteral("Образ не открыт: %1").arg(result.message));
                                  return;
                              }
                              m_imageDir = QFileInfo(file).absolutePath();
                              applyImage(result.object());
                          });
}

void RestoreImageDialog::applyImage(const QJsonObject &summary)
{
    m_imageId = str(summary, "id");
    m_imageName = str(summary, "name");
    m_path->setText(str(summary, "path"));
    m_summary = summary;
    m_choice.clear();
    fillChoices();
}

void RestoreImageDialog::fillChoices()
{
    m_syncing = true;
    m_partition->clear();
    int best = -1;
    int bestScore = -1;
    const QJsonArray disks = m_summary.value(QStringLiteral("inspect")).toObject().value(QStringLiteral("disks")).toArray();
    for (const QJsonValue &diskValue : disks) {
        const QJsonObject disk = diskValue.toObject();
        const QJsonArray parts = disk.value(QStringLiteral("partitions")).toArray();
        if (m_wholeDisk) {
            int saved = 0;
            for (const QJsonValue &value : parts)
                saved += value.toObject().value(QStringLiteral("available")).toBool() ? 1 : 0;
            if (saved == 0)
                continue;
            const bool whole = disk.value(QStringLiteral("whole")).toBool();
            QString text = QStringLiteral("%1 (%2, %3, разделов: %4)")
                               .arg(str(disk, "path"), tableText(str(disk, "table")), cloneSizeText(num(disk, "size")))
                               .arg(saved);
            if (!whole)
                text += QStringLiteral(", в образе не весь диск");
            m_partition->addItem(text, str(disk, "path"));
            const int score = whole ? 1 : 0;
            if (score > bestScore) {
                bestScore = score;
                best = m_partition->count() - 1;
            }
            continue;
        }
        for (const QJsonValue &value : parts) {
            const QJsonObject part = value.toObject();
            if (!part.value(QStringLiteral("available")).toBool())
                continue;
            QStringList bits{str(part, "fstype").isEmpty() ? QStringLiteral("без ФС") : str(part, "fstype")};
            if (!str(part, "label").isEmpty())
                bits.append(QStringLiteral("«%1»").arg(str(part, "label")));
            if (!str(part, "fstab_mount").isEmpty())
                bits.append(str(part, "fstab_mount"));
            QString text = QStringLiteral("%1 (%2), %3").arg(str(part, "path"), bits.join(QStringLiteral(", ")),
                                                              cloneSizeText(num(part, "size")));
            if (part.value(QStringLiteral("used")).isDouble() && str(part, "method") != QLatin1String("image"))
                text += QStringLiteral(", занято %1").arg(cloneSizeText(num(part, "used")));
            m_partition->addItem(text, str(part, "key"));
            // Раздел образа, похожий на цель (метка, точка, ФС), выбирается сразу.
            int score = 0;
            if (!m_target.label.isEmpty() && m_target.label == str(part, "label"))
                score += 4;
            if (!m_target.mount.isEmpty() && m_target.mount == str(part, "fstab_mount"))
                score += 4;
            if (!m_target.fstype.isEmpty() && m_target.fstype == str(part, "fstype"))
                score += 1;
            if (score > bestScore) {
                bestScore = score;
                best = m_partition->count() - 1;
            }
        }
    }
    m_partition->setCurrentIndex(best);
    m_partition->setEnabled(m_partition->count() > 0);
    m_syncing = false;
    updateBars();
    if (m_summary.isEmpty())
        return;
    if (m_imageId.isEmpty() || m_partition->count() == 0) {
        setNotReady(m_wholeDisk ? QStringLiteral("В образе нет дисков с сохранёнными разделами")
                                : QStringLiteral("В образе нет разделов, которые можно восстановить"));
        return;
    }
    requestPlan();
}

CloneInspect RestoreImageDialog::targetDisk() const
{
    CloneInspect inspect = parseCloneInspect(m_target.inspect);
    QList<CloneDisk> disks;
    for (const CloneDisk &disk : std::as_const(inspect.disks)) {
        if (disk.path == m_target.disk)
            disks.append(disk);
    }
    inspect.disks = disks;
    return inspect;
}

void RestoreImageDialog::updateBars()
{
    const CloneInspect inspect = targetDisk();
    if (inspect.disks.isEmpty()) {
        m_before->setDisks({});
        m_before->setPlaceholder(QStringLiteral("Разметка хоста не прочитана"));
    }
    const QString key = m_partition->currentData().toString();
    if (!m_wholeDisk) {
        const ClonePlanTarget *plan = m_plan.target(m_target.iid);
        const bool matched = !m_row.isEmpty() && activeAction(str(m_row, "action")) && relevant(str(m_row, "choice"));
        m_before->setDisks(cloneCurrentBars(inspect, matched ? plan : nullptr, key));
        if (matched)
            m_after->setDisks(clonePlanBars(inspect, plan, key));
        else {
            m_after->setDisks({});
            m_after->setPlaceholder(m_summary.isEmpty() ? QStringLiteral("Откройте образ") : QStringLiteral("Нет плана"));
        }
        return;
    }
    // Диск целиком: сейчас - все разделы диска отмечены как удаляемые, после - разделы образа.
    QList<PartitionDisk> before = cloneCurrentBars(inspect, nullptr);
    for (PartitionDisk &disk : before) {
        for (PartitionSegment &segment : disk.segments) {
            if (segment.kind == PartitionSegment::Partition) {
                segment.replaced = true;
                segment.toolTip += QStringLiteral("\nБудет удалён");
            }
        }
    }
    m_before->setDisks(before);
    const QJsonArray layout = m_disk.value(QStringLiteral("layout")).toArray();
    if (layout.isEmpty() || inspect.disks.isEmpty()) {
        m_after->setDisks({});
        m_after->setPlaceholder(m_summary.isEmpty() ? QStringLiteral("Откройте образ") : QStringLiteral("Нет плана"));
        return;
    }
    // Точки монтирования разделов образа - для подписей.
    QHash<QString, QString> mounts;
    for (const QJsonValue &diskValue : m_summary.value(QStringLiteral("inspect")).toObject().value(QStringLiteral("disks")).toArray()) {
        for (const QJsonValue &value : diskValue.toObject().value(QStringLiteral("partitions")).toArray())
            mounts.insert(str(value.toObject(), "key"), str(value.toObject(), "fstab_mount"));
    }
    const CloneDisk &target = inspect.disks.first();
    PartitionDisk after;
    after.title = QStringLiteral("%1, %2, %3 (как в образе)")
                      .arg(target.path, cloneSizeText(target.size), tableText(str(m_disk, "table")));
    after.size = target.size;
    qint64 cursor = Mib;
    QList<PartitionSegment> segments;
    for (const QJsonValue &value : layout) {
        const QJsonObject entry = value.toObject();
        PartitionSegment segment;
        segment.kind = str(entry, "key").isEmpty() ? PartitionSegment::Partition : PartitionSegment::Created;
        segment.unavailable = str(entry, "key").isEmpty();
        segment.key = str(entry, "key");
        // Размер раздела с заново создаваемой ФС тянется правым краем: от данных до места диска.
        segment.resizable = entry.value(QStringLiteral("resizable")).toBool() && !segment.key.isEmpty();
        segment.minSize = num(entry, "min_size");
        segment.maxSize = num(entry, "max_size");
        segment.minStart = num(entry, "start");
        segment.maxEnd = num(entry, "start") + num(entry, "max_size");
        segment.start = num(entry, "start");
        segment.size = num(entry, "size");
        segment.fstype = entry.value(QStringLiteral("swap")).toBool() ? QStringLiteral("swap") : str(entry, "fstype");
        const int number = entry.value(QStringLiteral("number")).toInt();
        QStringList bits{QString::number(number)};
        if (!segment.fstype.isEmpty())
            bits.append(segment.fstype);
        const QString mount = mounts.value(segment.key);
        if (!mount.isEmpty())
            bits.append(mount);
        else if (!str(entry, "label").isEmpty())
            bits.append(str(entry, "label"));
        segment.text = bits.join(QLatin1Char(' '));
        QStringList tip{QStringLiteral("Раздел %1 (в образе %2)").arg(number).arg(str(entry, "path")),
                        QStringLiteral("Размер: %1").arg(cloneSizeText(segment.size))};
        if (entry.value(QStringLiteral("skipped")).toBool())
            tip.append(QStringLiteral("Не восстанавливается: раздел будет пустым"));
        else if (segment.unavailable)
            tip.append(QStringLiteral("В образе нет данных раздела: он будет пустым"));
        if (segment.resizable)
            tip.append(QStringLiteral("Размер: от %1 до %2 (тяните правый край)")
                           .arg(cloneSizeText(segment.minSize), cloneSizeText(segment.maxSize)));
        if (!str(entry, "fs_uuid").isEmpty())
            tip.append(QStringLiteral("UUID: %1").arg(str(entry, "fs_uuid")));
        segment.toolTip = tip.join(QLatin1Char('\n'));
        if (segment.start - cursor >= 8 * Mib) {
            PartitionSegment gap;
            gap.kind = PartitionSegment::Free;
            gap.start = cursor;
            gap.size = segment.start - cursor;
            gap.text = QStringLiteral("свободно");
            gap.toolTip = QStringLiteral("Свободно: %1").arg(cloneSizeText(gap.size));
            segments.append(gap);
        }
        cursor = std::max(cursor, segment.start + segment.size);
        segments.append(segment);
    }
    if (target.size - cursor >= 8 * Mib) {
        PartitionSegment tail;
        tail.kind = PartitionSegment::Free;
        tail.start = cursor;
        tail.size = target.size - cursor;
        tail.text = QStringLiteral("свободно");
        tail.toolTip = QStringLiteral("Свободно: %1").arg(cloneSizeText(tail.size));
        segments.append(tail);
    }
    after.segments = segments;
    m_after->setDisks({after});
}

bool RestoreImageDialog::relevant(const QString &value) const
{
    const qsizetype colon = value.indexOf(QLatin1Char(':'));
    if (colon < 0)
        return false;
    const QString action = value.left(colon);
    const QString ref = value.mid(colon + 1);
    if (!m_target.device.isEmpty()) {
        return ref == m_target.device
               && (action == QLatin1String("replace") || action == QLatin1String("replace_live")
                   || action == QLatin1String("replace_reboot") || action == QLatin1String("merge"));
    }
    if (action != QLatin1String("free"))
        return false;
    // Свободная область плана - по диску и началу: её начало может отличаться выравниванием.
    const qsizetype last = ref.lastIndexOf(QLatin1Char(':'));
    if (last < 0 || ref.left(last) != m_target.disk)
        return false;
    const qint64 origin = ref.mid(last + 1).toLongLong();
    return origin >= m_target.start - Mib && origin < m_target.start + m_target.size;
}

void RestoreImageDialog::requestPlan()
{
    const QString key = m_partition->currentData().toString();
    if (m_imageId.isEmpty() || key.isEmpty())
        return;
    m_ready = false;
    m_restore->setEnabled(false);
    if (m_wholeDisk) {
        const int seq = ++m_planSeq;
        const QJsonObject body{{QStringLiteral("source"), m_imageId},
                               {QStringLiteral("targets"), QJsonArray{m_target.iid}},
                               {QStringLiteral("disk"), diskBody()}};
        m_hint->setText(QStringLiteral("Проверка…"));
        m_connection->request("POST", QStringLiteral("/clone/plan"), body, {}, this, [this, seq](const ApiResult &result) {
            if (seq != m_planSeq)
                return;
            if (!result.ok) {
                setNotReady(result.code == QLatin1String("stale")
                                ? QStringLiteral("Разметка хоста прочитана давно или образ закрыт: обновите разметку и откройте образ заново")
                                : QStringLiteral("План не построен: %1").arg(result.message));
                return;
            }
            applyPlan(result.object());
        });
        return;
    }
    QString pin = m_choice;
    if (pin.isEmpty() && !m_target.device.isEmpty())
        pin = QStringLiteral("replace:") + m_target.device;
    else if (pin.isEmpty())
        pin = QStringLiteral("free:%1:%2").arg(m_target.disk).arg(m_target.start);
    m_sentChoice = pin;
    const int seq = ++m_planSeq;
    const QJsonObject body{{QStringLiteral("source"), m_imageId},
                           {QStringLiteral("partitions"), QJsonArray{QJsonObject{{QStringLiteral("key"), key}}}},
                           {QStringLiteral("targets"), QJsonArray{m_target.iid}},
                           {QStringLiteral("pins"), QJsonObject{{m_target.iid, QJsonObject{{key, pin}}}}},
                           {QStringLiteral("allow_reboot"), m_reboot->isChecked()}};
    m_hint->setText(QStringLiteral("Проверка…"));
    m_connection->request("POST", QStringLiteral("/clone/plan"), body, {}, this, [this, seq](const ApiResult &result) {
        if (seq != m_planSeq)
            return;
        if (!result.ok) {
            setNotReady(result.code == QLatin1String("stale")
                            ? QStringLiteral("Разметка хоста прочитана давно или образ закрыт: обновите разметку и откройте образ заново")
                            : QStringLiteral("План не построен: %1").arg(result.message));
            return;
        }
        applyPlan(result.object());
    });
}

void RestoreImageDialog::applyPlan(const QJsonObject &plan)
{
    // Ответы на прежние запросы плана больше не нужны.
    ++m_planSeq;
    const QJsonObject item = plan.value(QStringLiteral("targets")).toArray().first().toObject();
    m_plan = parseClonePlan(plan);
    m_planHash = str(plan, "plan_hash");
    if (m_wholeDisk) {
        m_disk = item.value(QStringLiteral("disk")).toObject();
        m_row = {};
        updateBars();
        fillLayoutTable();
        const QString reason = str(m_disk, "reason").isEmpty() ? str(item, "reason") : str(m_disk, "reason");
        const QStringList warnings = m_disk.value(QStringLiteral("warnings")).toVariant().toStringList();
        if (!reason.isEmpty() && m_disk.value(QStringLiteral("recovery")).toBool() && !m_planHash.isEmpty()) {
            // Диск занят на работающей системе: то же восстановление выполнит задание DNO Recovery.
            setNotReady(reason);
            m_viaRecovery = true;
            m_ready = true;
            m_restore->setText(QStringLiteral("Восстановить в DNO Recovery…"));
            m_restore->setEnabled(true);
            QStringList lines{QStringLiteral("На работающей системе диск не освободить: восстановление выполнит задание "
                                             "DNO Recovery. Хост перезагрузится в DNO Recovery, получит образ с сервера, "
                                             "восстановит диск и вернётся в систему; ход виден на экране консоли (VNC).")};
            lines += warnings;
            m_hint->setText(lines.join(QLatin1Char('\n')));
            return;
        }
        if (!reason.isEmpty() || m_disk.isEmpty()) {
            setNotReady(reason.isEmpty() ? QStringLiteral("Диск образа сюда не восстановить") : reason);
            return;
        }
        m_hint->setText(warnings.join(QLatin1Char('\n')));
        m_ready = !m_planHash.isEmpty();
        m_restore->setEnabled(m_ready);
        return;
    }
    m_row = item.value(QStringLiteral("rows")).toArray().first().toObject();
    QList<QJsonObject> choices;
    for (const QJsonValue &value : m_row.value(QStringLiteral("choices")).toArray()) {
        if (relevant(str(value.toObject(), "value")))
            choices.append(value.toObject());
    }
    QString firstEnabled;
    for (const QJsonObject &choice : std::as_const(choices)) {
        if (choice.value(QStringLiteral("enabled")).toBool()) {
            firstEnabled = str(choice, "value");
            break;
        }
    }
    const QString chosen = str(m_row, "choice");
    const bool matched = relevant(chosen) && activeAction(str(m_row, "action"));
    if (!matched && !firstEnabled.isEmpty() && firstEnabled != m_sentChoice) {
        // Закреплённый выбор недоступен (например, смонтированный раздел заменяется на лету): первый доступный.
        m_choice = firstEnabled;
        requestPlan();
        return;
    }
    m_syncing = true;
    m_method->clear();
    auto *model = qobject_cast<QStandardItemModel *>(m_method->model());
    for (const QJsonObject &choice : std::as_const(choices)) {
        m_method->addItem(str(choice, "text"), str(choice, "value"));
        const int row = m_method->count() - 1;
        const QString reason = str(choice, "reason");
        if (!reason.isEmpty())
            m_method->setItemData(row, reason, Qt::ToolTipRole);
        if (model && !choice.value(QStringLiteral("enabled")).toBool())
            model->item(row)->setEnabled(false);
    }
    m_method->setCurrentIndex(m_method->findData(matched ? chosen : m_sentChoice));
    m_method->setEnabled(m_method->count() > 1);
    m_syncing = false;
    updateBars();
    if (matched) {
        m_choice = chosen;
        QStringList lines;
        const QString action = str(m_row, "action");
        if (action == QLatin1String("free"))
            lines.append(QStringLiteral("Новый раздел %1 на %2").arg(cloneSizeText(num(m_row, "size")), str(m_row, "disk")));
        if (!str(m_row, "mount").isEmpty())
            lines.append(QStringLiteral("Подключение: %1 (строка в /etc/fstab)").arg(str(m_row, "mount")));
        lines += m_row.value(QStringLiteral("warnings")).toVariant().toStringList();
        m_hint->setText(lines.join(QLatin1Char('\n')));
        m_ready = !m_planHash.isEmpty();
        m_restore->setEnabled(m_ready);
        return;
    }
    // Причина: недоступный вариант этой цели, место, поток образа.
    QString reason;
    for (const QJsonObject &choice : std::as_const(choices)) {
        if (!choice.value(QStringLiteral("enabled")).toBool() && !str(choice, "reason").isEmpty()) {
            reason = str(choice, "reason");
            break;
        }
    }
    const qint64 need = num(m_row, "min_size");
    if (reason.isEmpty() && choices.isEmpty() && !str(m_row, "reason").isEmpty() && need <= m_target.size)
        reason = str(m_row, "reason");
    if (reason.isEmpty() && need > m_target.size) {
        reason = (m_target.device.isEmpty() ? QStringLiteral("Свободного места меньше, чем нужно разделу образа: не меньше %1")
                                            : QStringLiteral("Раздел меньше, чем нужно разделу образа: не меньше %1"))
                     .arg(cloneSizeText(need));
    }
    if (reason.isEmpty()) {
        reason = m_target.device.isEmpty() ? QStringLiteral("В это свободное место раздел образа не восстановить")
                                           : QStringLiteral("Этот раздел нельзя заменить: он используется или нужен "
                                                            "работающей системе");
    }
    if (reason.contains(QStringLiteral("Разрешить перезагрузку целей")))
        reason = QStringLiteral("Нужна перезагрузка хоста: включите «Разрешить перезагрузку хоста»");
    setNotReady(reason);
}

void RestoreImageDialog::setNotReady(const QString &reason)
{
    m_ready = false;
    m_viaRecovery = false;
    m_restore->setText(QStringLiteral("Восстановить"));
    m_restore->setEnabled(false);
    m_hint->setText(reason);
}

QJsonObject RestoreImageDialog::runBody() const
{
    const QString key = m_partition->currentData().toString();
    if (m_wholeDisk) {
        return {{QStringLiteral("action"), QStringLiteral("clone")},
                {QStringLiteral("source"), m_imageId},
                {QStringLiteral("targets"), QJsonArray{m_target.iid}},
                {QStringLiteral("disk"), diskBody()},
                {QStringLiteral("options"), QJsonObject{{QStringLiteral("transport"), QStringLiteral("relay")},
                                                        {QStringLiteral("parallel"), 1},
                                                        {QStringLiteral("compression"), QStringLiteral("auto")},
                                                        {QStringLiteral("screen"), false},
                                                        {QStringLiteral("confirm"), true},
                                                        {QStringLiteral("plan_hash"), m_planHash}}}};
    }
    return {{QStringLiteral("action"), QStringLiteral("clone")},
            {QStringLiteral("source"), m_imageId},
            {QStringLiteral("partitions"), QJsonArray{QJsonObject{{QStringLiteral("key"), key}}}},
            {QStringLiteral("targets"), QJsonArray{m_target.iid}},
            {QStringLiteral("pins"), QJsonObject{{m_target.iid, QJsonObject{{key, m_choice}}}}},
            {QStringLiteral("allow_reboot"), m_reboot->isChecked()},
            {QStringLiteral("options"), QJsonObject{{QStringLiteral("transport"), QStringLiteral("relay")},
                                                    {QStringLiteral("parallel"), 1},
                                                    {QStringLiteral("compression"), QStringLiteral("auto")},
                                                    {QStringLiteral("screen"), false},
                                                    {QStringLiteral("confirm"), true},
                                                    {QStringLiteral("plan_hash"), m_planHash}}}};
}

QString RestoreImageDialog::confirmText() const
{
    if (m_wholeDisk) {
        QString text = QStringLiteral("Восстановить на хосте %1 диск образа «%2»:\n%3\n\nна диск %4 целиком.")
                           .arg(m_target.host, m_imageName, m_partition->currentText(), m_target.disk);
        QStringList what;
        for (int row = 0; row < m_table->rowCount(); ++row) {
            const QTableWidgetItem *first = m_table->item(row, 0);
            const QTableWidgetItem *target = m_table->item(row, 2);
            if (!first || !target)
                continue;
            const QWidget *sizeWidget = m_table->cellWidget(row, 4);
            const QString size = sizeWidget ? cloneSizeText(qint64(qobject_cast<const QDoubleSpinBox *>(sizeWidget)->value() * Gib))
                                            : m_table->item(row, 4)->text();
            what.append(QStringLiteral("%1 -> %2, %3%4").arg(first->text(), target->text(), size,
                                                               first->checkState() == Qt::Checked ? QString()
                                                                                                  : QStringLiteral(", пустой")));
        }
        if (!what.isEmpty())
            text += QStringLiteral("\n\n") + what.join(QLatin1Char('\n'));
        if (m_viaRecovery)
            text += QStringLiteral("\n\nДиск занят работающей системой: хост перезагрузится в DNO Recovery, получит образ "
                                   "с сервера, восстановит диск и вернётся в систему. Программы на хосте закроются, "
                                   "пользователи будут отключены. При ошибке хост останется в DNO Recovery.");
        if (m_align->currentData().toString() != QLatin1String("keep"))
            text += QStringLiteral("\nЛишнее место: %1.").arg(m_align->currentText().toLower());
        const QStringList warnings = m_disk.value(QStringLiteral("warnings")).toVariant().toStringList();
        if (!warnings.isEmpty())
            text += QStringLiteral("\n\nВнимание:\n") + warnings.join(QLatin1Char('\n'));
        return text + QStringLiteral("\n\nПродолжить?");
    }
    QString text = QStringLiteral("Восстановить на хосте %1 раздел образа «%2»:\n%3\n\nКуда: %4\nСпособ: %5")
                       .arg(m_target.host, m_imageName, m_partition->currentText(), m_target.text, m_method->currentText());
    const QStringList warnings = m_row.value(QStringLiteral("warnings")).toVariant().toStringList();
    if (!warnings.isEmpty())
        text += QStringLiteral("\n\nВнимание:\n") + warnings.join(QLatin1Char('\n'));
    return text + QStringLiteral("\n\nПродолжить?");
}

void RestoreImageDialog::accept()
{
    if (!m_ready)
        return;
    QMessageBox box(QMessageBox::Warning, titleText, confirmText(), QMessageBox::Yes | QMessageBox::No, this);
    box.setDefaultButton(QMessageBox::No);
    box.button(QMessageBox::Yes)->setText(QStringLiteral("Восстановить"));
    if (box.exec() != QMessageBox::Yes)
        return;
    QDialog::accept();
}

QJsonObject RestoreImageDialog::diskBody() const
{
    QJsonObject sizes;
    for (auto it = m_sizes.cbegin(); it != m_sizes.cend(); ++it)
        sizes.insert(it.key(), double(it.value()));
    QJsonArray skip;
    for (const QString &key : m_skip)
        skip.append(key);
    return {{QStringLiteral("image"), m_partition->currentData().toString()},
            {QStringLiteral("target"), m_target.disk},
            {QStringLiteral("align"), m_align->currentData().toString()},
            {QStringLiteral("sizes"), sizes},
            {QStringLiteral("skip"), skip}};
}

QJsonObject RestoreImageDialog::recoveryRestore() const
{
    if (!m_viaRecovery)
        return {};
    return {{QStringLiteral("image"), m_path->text()}, {QStringLiteral("disk"), diskBody()}};
}

void RestoreImageDialog::schedulePlan()
{
    m_ready = false;
    m_restore->setEnabled(false);
    m_planTimer->start();
}

void RestoreImageDialog::setPartitionSize(const QString &key, qint64 bytes)
{
    const qint64 size = std::max<qint64>(Mib, bytes / Mib * Mib);
    if (m_sizes.value(key, -1) == size)
        return;
    m_sizes.insert(key, size);
    schedulePlan();
}

void RestoreImageDialog::setPartitionSkipped(const QString &key, bool skipped)
{
    if (m_skip.contains(key) == skipped)
        return;
    if (skipped) {
        m_skip.insert(key);
        m_sizes.remove(key);
    } else {
        m_skip.remove(key);
    }
    schedulePlan();
}

void RestoreImageDialog::fillLayoutTable()
{
    QHash<QString, QString> mounts;
    for (const QJsonValue &diskValue : m_summary.value(QStringLiteral("inspect")).toObject().value(QStringLiteral("disks")).toArray()) {
        for (const QJsonValue &value : diskValue.toObject().value(QStringLiteral("partitions")).toArray())
            mounts.insert(str(value.toObject(), "key"), str(value.toObject(), "fstab_mount"));
    }
    QList<QJsonObject> entries;
    for (const QJsonValue &value : m_disk.value(QStringLiteral("layout")).toArray())
        entries.append(value.toObject());
    std::sort(entries.begin(), entries.end(), [](const QJsonObject &a, const QJsonObject &b) { return num(a, "start") < num(b, "start"); });
    const QSignalBlocker blocker(m_table);
    m_table->clearContents();
    m_table->setRowCount(int(entries.size()));
    for (int row = 0; row < entries.size(); ++row) {
        const QJsonObject &entry = entries.at(row);
        const QString imageKey = str(entry, "image_key").isEmpty() ? str(entry, "key") : str(entry, "image_key");
        const bool skipped = entry.value(QStringLiteral("skipped")).toBool();
        const bool hasData = !str(entry, "key").isEmpty() || skipped;
        auto *what = new QTableWidgetItem(str(entry, "path").isEmpty() ? imageKey : str(entry, "path"));
        what->setData(Qt::UserRole, imageKey);
        if (hasData) {
            what->setFlags(Qt::ItemIsEnabled | Qt::ItemIsUserCheckable);
            what->setCheckState(skipped ? Qt::Unchecked : Qt::Checked);
            what->setToolTip(skipped ? QStringLiteral("Не восстанавливается: раздел создаётся пустым")
                                     : QStringLiteral("Снимите флажок, чтобы создать раздел пустым"));
        } else {
            what->setFlags(Qt::ItemIsEnabled);
            what->setToolTip(QStringLiteral("В образе нет данных раздела: он будет создан пустым"));
        }
        m_table->setItem(row, 0, what);
        QStringList fs;
        const QString fstype = entry.value(QStringLiteral("swap")).toBool() ? QStringLiteral("swap") : str(entry, "fstype");
        fs.append(fstype.isEmpty() ? QStringLiteral("без ФС") : fstype);
        if (!mounts.value(imageKey).isEmpty())
            fs.append(mounts.value(imageKey));
        else if (!str(entry, "label").isEmpty())
            fs.append(QStringLiteral("«%1»").arg(str(entry, "label")));
        if (entry.value(QStringLiteral("image")).toBool())
            fs.append(QStringLiteral("образ раздела"));
        if (!hasData || skipped)
            fs.append(QStringLiteral("пустой"));
        m_table->setItem(row, 1, new QTableWidgetItem(fs.join(QStringLiteral(", "))));
        const int number = entry.value(QStringLiteral("number")).toInt();
        m_table->setItem(row, 2, new QTableWidgetItem(partitionPath(m_target.disk, number)));
        m_table->setItem(row, 3, new QTableWidgetItem(cloneSizeText(num(entry, "start"))));
        const qint64 size = num(entry, "size");
        if (entry.value(QStringLiteral("resizable")).toBool() && !skipped && !str(entry, "key").isEmpty()) {
            auto *spin = new QDoubleSpinBox;
            spin->setDecimals(2);
            spin->setSuffix(QStringLiteral(" ГиБ"));
            spin->setSingleStep(1.0);
            spin->setKeyboardTracking(false);
            spin->setRange(double(num(entry, "min_size")) / Gib, double(num(entry, "max_size")) / Gib);
            spin->setValue(double(size) / Gib);
            spin->setToolTip(QStringLiteral("От %1 (данные раздела) до %2 (место диска)")
                                 .arg(cloneSizeText(num(entry, "min_size")), cloneSizeText(num(entry, "max_size"))));
            const QString key = str(entry, "key");
            connect(spin, &QDoubleSpinBox::valueChanged, this, [this, key, size](double value) {
                const qint64 bytes = qint64(value * double(Gib));
                // Поле показывает ГиБ с округлением: значение, равное нынешнему, размер не меняет.
                if (qAbs(bytes - size) >= Mib)
                    setPartitionSize(key, bytes);
            });
            m_table->setCellWidget(row, 4, spin);
            m_table->setItem(row, 4, new QTableWidgetItem);
        } else {
            auto *item = new QTableWidgetItem(cloneSizeText(size));
            item->setToolTip(QStringLiteral("Размер как в образе: EFI, /boot, подкачка и образы разделов не меняются"));
            m_table->setItem(row, 4, item);
        }
    }
}

void RestoreImageDialog::onLayoutItemChanged(QTableWidgetItem *item)
{
    if (!item || item->column() != 0 || !(item->flags() & Qt::ItemIsUserCheckable))
        return;
    setPartitionSkipped(item->data(Qt::UserRole).toString(), item->checkState() != Qt::Checked);
}

} // namespace dno
