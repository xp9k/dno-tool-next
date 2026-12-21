#include "ui/tools/clonewizard.h"
#include "core/coreconnection.h"
#include "protocol/configfile.h"
#include "ui/common/combodelegate.h"
#include "ui/common/flowprogress.h"
#include "ui/common/hintlabel.h"
#include "ui/common/icons.h"
#include "ui/common/viewstate.h"
#include "ui/main/devicetree.h"

#include <QAbstractButton>
#include <QApplication>
#include <QButtonGroup>
#include <QCheckBox>
#include <QCloseEvent>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QGridLayout>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QPainter>
#include <QPainterPath>
#include <QPixmap>
#include <QPlainTextEdit>
#include <QPolygonF>
#include <QPushButton>
#include <QRadioButton>
#include <QSettings>
#include <QSlider>
#include <QSplitter>
#include <QStackedWidget>
#include <QStandardItemModel>
#include <QStyle>
#include <QTextBrowser>
#include <QTextDocument>
#include <QTimer>
#include <QTreeView>
#include <QTreeWidget>
#include <QUuid>
#include <QVBoxLayout>

#include <algorithm>
#include <functional>

namespace dno {

namespace {

const QStringList Terminal{QStringLiteral("done"), QStringLiteral("failed"), QStringLiteral("cancelled")};
const QStringList Flowing{QStringLiteral("connecting"), QStringLiteral("preparing"), QStringLiteral("running"),
                          QStringLiteral("transferring"), QStringLiteral("finishing"), QStringLiteral("inspecting"),
                          QStringLiteral("finalizing"), QStringLiteral("rebooting")};
const QColor ErrorColor(0xd9, 0x30, 0x25);

QString str(const QJsonObject &object, const char *key)
{
    return object.value(QLatin1String(key)).toString();
}

QString durationText(double seconds)
{
    if (seconds < 0 || seconds > 360000)
        return {};
    const qint64 total = qint64(seconds + 0.5);
    const qint64 hours = total / 3600;
    const qint64 minutes = (total % 3600) / 60;
    const qint64 rest = total % 60;
    if (hours > 0)
        return QStringLiteral("%1:%2:%3").arg(hours).arg(minutes, 2, 10, QLatin1Char('0')).arg(rest, 2, 10, QLatin1Char('0'));
    return QStringLiteral("%1:%2").arg(minutes).arg(rest, 2, 10, QLatin1Char('0'));
}

void walkItems(QStandardItem *parent, const std::function<void(QStandardItem *, QStandardItem *, int)> &visit)
{
    for (int row = 0; row < parent->rowCount(); ++row) {
        QStandardItem *child = parent->child(row);
        if (!child)
            continue;
        visit(child, parent, row);
        walkItems(child, visit);
    }
}

void collectNames(const QJsonArray &nodes, QHash<QString, QString> &names)
{
    for (const QJsonValue &value : nodes) {
        const QJsonObject node = value.toObject();
        if (node.value(QStringLiteral("kind")).toString() == QLatin1String("host")) {
            const QJsonObject host = node.value(QStringLiteral("host")).toObject();
            const QString name = host.value(QStringLiteral("name")).toString();
            names.insert(host.value(QStringLiteral("iid")).toString(),
                         name.isEmpty() ? host.value(QStringLiteral("host")).toString() : name);
        } else {
            collectNames(node.value(QStringLiteral("children")).toArray(), names);
        }
    }
}

QString inspectSummary(const CloneInspect &inspect)
{
    int parts = 0;
    for (const CloneDisk &disk : inspect.disks)
        parts += int(disk.partitions.size());
    return QStringLiteral("Дисков: %1, разделов: %2, свободно: %3")
        .arg(inspect.disks.size())
        .arg(parts)
        .arg(cloneSizeText(inspect.freeBytes()));
}

using TargetBadge = CloneWizardDialog::TargetBadge;
constexpr auto NoBadge = CloneWizardDialog::NoBadge, SourceBadge = CloneWizardDialog::SourceBadge,
               QuestionBadge = CloneWizardDialog::QuestionBadge, QueuedBadge = CloneWizardDialog::QueuedBadge,
               BusyBadge = CloneWizardDialog::BusyBadge, ErrorBadge = CloneWizardDialog::ErrorBadge,
               OkBadge = CloneWizardDialog::OkBadge, PartialBadge = CloneWizardDialog::PartialBadge,
               BlockedBadge = CloneWizardDialog::BlockedBadge, SkippedBadge = CloneWizardDialog::SkippedBadge;

// Значок состояния цели поверх монитора темы: цветной круг справа внизу с рисунком.
void paintBadge(QPainter &painter, const QRectF &rect, int badge)
{
    static const QHash<int, QColor> colors{
        {SourceBadge, QColor(0x2f, 0x80, 0xed)}, {QuestionBadge, QColor(0x8a, 0x8a, 0x8a)},
        {QueuedBadge, QColor(0x8a, 0x8a, 0x8a)}, {BusyBadge, QColor(0x2f, 0x80, 0xed)},
        {ErrorBadge, ErrorColor}, {OkBadge, QColor(0x2e, 0x9d, 0x4f)}, {PartialBadge, QColor(0xe0, 0x9b, 0x10)},
        {BlockedBadge, ErrorColor}, {SkippedBadge, QColor(0x8a, 0x8a, 0x8a)}};
    painter.setRenderHint(QPainter::Antialiasing);
    const qreal d = rect.width();
    painter.setPen(QPen(QColor(255, 255, 255), std::max<qreal>(1.0, d * 0.08)));
    painter.setBrush(colors.value(badge, QColor(0x8a, 0x8a, 0x8a)));
    painter.drawEllipse(rect.adjusted(d * 0.04, d * 0.04, -d * 0.04, -d * 0.04));
    QPen glyph(QColor(255, 255, 255), std::max<qreal>(1.2, d * 0.13), Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
    painter.setPen(glyph);
    painter.setBrush(Qt::NoBrush);
    const auto at = [&](qreal x, qreal y) { return QPointF(rect.left() + x * d, rect.top() + y * d); };
    switch (badge) {
    case OkBadge:
        painter.drawPolyline(QPolygonF({at(0.27, 0.52), at(0.44, 0.68), at(0.73, 0.35)}));
        break;
    case ErrorBadge:
        painter.drawLine(at(0.33, 0.33), at(0.67, 0.67));
        painter.drawLine(at(0.67, 0.33), at(0.33, 0.67));
        break;
    case PartialBadge:
    case BlockedBadge:
        painter.drawLine(at(0.5, 0.25), at(0.5, 0.56));
        painter.drawPoint(at(0.5, 0.74));
        break;
    case SkippedBadge:
        painter.drawLine(at(0.3, 0.5), at(0.7, 0.5));
        break;
    case BusyBadge:
        for (qreal x : {0.3, 0.5, 0.7})
            painter.drawPoint(at(x, 0.5));
        break;
    case QueuedBadge:
        painter.drawPolyline(QPolygonF({at(0.5, 0.27), at(0.5, 0.5), at(0.67, 0.6)}));
        break;
    case SourceBadge:
        painter.drawLine(at(0.5, 0.72), at(0.5, 0.3));
        painter.drawPolyline(QPolygonF({at(0.32, 0.46), at(0.5, 0.28), at(0.68, 0.46)}));
        break;
    case QuestionBadge: {
        QPainterPath path;
        path.moveTo(at(0.36, 0.38));
        path.cubicTo(at(0.36, 0.2), at(0.66, 0.2), at(0.64, 0.38));
        path.cubicTo(at(0.62, 0.5), at(0.5, 0.48), at(0.5, 0.6));
        painter.drawPath(path);
        painter.drawPoint(at(0.5, 0.76));
        break;
    }
    default:
        break;
    }
}

QIcon badgedIcon(const QString &monitor, int badge)
{
    const QIcon base = icons::icon(monitor);
    if (badge == NoBadge)
        return base;
    QIcon out;
    for (int size : {16, 20, 24, 32, 40, 48, 64}) {
        QPixmap pixmap = base.pixmap(QSize(size, size), 1.0);
        if (pixmap.isNull())
            continue;
        pixmap.setDevicePixelRatio(1.0);
        QPainter painter(&pixmap);
        const qreal d = std::max<qreal>(9.0, size * 0.58);
        paintBadge(painter, QRectF(size - d, size - d, d, d), badge);
        painter.end();
        out.addPixmap(pixmap);
    }
    return out;
}

// Строка плана для подсказки цели: что будет с разделом источника.
QString planRowText(const ClonePlanRow &row)
{
    QString head = cloneShortName(row.key);
    if (!row.fstype.isEmpty() || row.swap)
        head += QStringLiteral(" (%1)").arg(row.swap ? QStringLiteral("swap") : row.fstype);
    QString text;
    if (row.action == QLatin1String("replace")) {
        text = QStringLiteral("заменит %1%2, прежние данные будут уничтожены")
                   .arg(row.device, row.targetMount.isEmpty() ? QString() : QStringLiteral(" (") + row.targetMount + QLatin1Char(')'));
    } else if (row.action == QLatin1String("free")) {
        text = QStringLiteral("новый раздел %1 на %2").arg(cloneSizeText(row.size), row.disk);
    } else if (row.action == QLatin1String("shrink")) {
        text = QStringLiteral("новый раздел %1, %2 уменьшится до %3").arg(cloneSizeText(row.size), row.shrink,
                                                                          cloneSizeText(row.shrinkTo));
        if (!row.shrinkUnmount.isEmpty())
            text += QStringLiteral(", на время сжатия отключится от %1").arg(row.shrinkUnmount.join(QStringLiteral(", ")));
    } else if (row.action == QLatin1String("merge")) {
        return QStringLiteral("%1: файлы скопируются в %2%3, раздел не очищается").arg(
            head, row.device, row.targetMount.isEmpty() ? QString() : QStringLiteral(" (") + row.targetMount + QLatin1Char(')'));
    } else if (row.action == QLatin1String("skip")) {
        return QStringLiteral("%1: не переносится (выбрано в плане)").arg(head);
    } else {
        return QStringLiteral("%1: нет места%2").arg(head, row.reason.isEmpty() ? QString() : QStringLiteral(": ") + row.reason);
    }
    if (row.image)
        text += QStringLiteral(", образом");
    if (row.choice.contains(QLatin1String("_reboot")))
        text += QStringLiteral(", с перезагрузкой цели");
    if (!row.mount.isEmpty() && row.action != QLatin1String("replace"))
        text += QStringLiteral(", подключение %1").arg(row.mount);
    return QStringLiteral("%1: %2").arg(head, text);
}

} // namespace

CloneWizardDialog::CloneWizardDialog(CoreConnection *connection, const QJsonArray &tree, QWidget *parent)
    : QDialog(parent), m_connection(connection)
{
    setSizeGripEnabled(true);
    setWindowTitle(QStringLiteral("Клонирование разделов"));
    setMinimumSize(820, 540);
    resize(1220, 780);
    collectNames(tree, m_names);
    m_animator = new FlowAnimator(this);

    auto *right = new QVBoxLayout(this);
    m_stack = new QStackedWidget;
    m_stack->addWidget(buildSourcePage());
    m_stack->addWidget(buildTargetsPage());
    m_stack->addWidget(buildOptionsPage());
    m_stack->addWidget(buildRunPage());
    right->addWidget(m_stack, 1);
    auto *bottom = new QHBoxLayout;
    m_status = new QLabel(QStringLiteral("Отметьте хост-источник"));
    m_status->setTextInteractionFlags(Qt::TextSelectableByMouse);
    bottom->addWidget(m_status, 1);
    m_back = new QPushButton(QStringLiteral("< Назад"));
    m_next = new QPushButton(QStringLiteral("Далее >"));
    m_next->setDefault(true);
    m_close = new QPushButton(QStringLiteral("Закрыть"));
    bottom->addWidget(m_back);
    bottom->addWidget(m_next);
    bottom->addWidget(m_close);
    right->addLayout(bottom);
    connect(m_back, &QPushButton::clicked, this, &CloneWizardDialog::goBack);
    connect(m_next, &QPushButton::clicked, this, &CloneWizardDialog::goNext);
    connect(m_close, &QPushButton::clicked, this, &CloneWizardDialog::reject);

    m_sourceTree->setSingleCheck(true);
    m_sourceTree->loadSnapshot(tree);
    m_targetTree->loadSnapshot(tree);
    buildTargetColumns();
    m_targetTree->setHostIconProvider([this](const QString &iid, bool) { return targetIcon(iid); });
    connect(m_sourceTree, &DeviceTreeView::checkedChanged, this, [this] {
        if (sourceIid() != m_shownSource)
            m_sourceTimer->start();
    });
    connect(m_targetTree, &DeviceTreeView::checkedChanged, this, [this] {
        if (m_planSyncing)
            return;
        refreshTargets();
        m_planTimer->start();
    });
    connect(m_targetTree->selectionModel(), &QItemSelectionModel::currentChanged, this, [this](const QModelIndex &index) {
        const QString iid = index.siblingAtColumn(TargetHostColumn).data(DeviceTreeView::IidRole).toString();
        if (!iid.isEmpty())
            showPlanFor(iid);
    });

    m_settings = new QSettings(ViewState::fileName(), configfile::settingsFormat(), this);
    m_settings->beginGroup(QStringLiteral("clone"));
    restoreState();
    m_imagePath->hide();
    m_openImage->hide();
    m_saveRow->hide();
    refreshSource();
    setPage(SourcePage);
}

QWidget *CloneWizardDialog::buildSourcePage()
{
    auto *page = new QWidget;
    auto *layout = new QVBoxLayout(page);
    layout->setContentsMargins(0, 0, 0, 0);
    m_sourceIntro = new HintLabel(QStringLiteral("Выберите хост-источник (его разметка будет проанализирована) или откройте "
                                                 "сохранённый образ. Отметьте разделы, которые нужно перенести на машины-цели "
                                                 "или сохранить в образ. Недоступные разделы показаны с причиной."));
    m_sourceIntro->setWordWrap(true);
    layout->addWidget(m_sourceIntro);

    auto *modes = new QGridLayout;
    modes->setContentsMargins(0, 0, 0, 0);
    m_fromHost = new QRadioButton(QStringLiteral("Хост"));
    m_fromImage = new QRadioButton(QStringLiteral("Образ"));
    auto *fromGroup = new QButtonGroup(page);
    fromGroup->addButton(m_fromHost);
    fromGroup->addButton(m_fromImage);
    m_fromHost->setChecked(true);
    m_imagePath = new QLineEdit;
    m_imagePath->setReadOnly(true);
    m_imagePath->setPlaceholderText(QStringLiteral("Образ не открыт"));
    m_openImage = new QPushButton(QStringLiteral("Открыть образ…"));
    m_openImage->setToolTip(QStringLiteral("Файл образа, сохранённого этим мастером (*.dnoimg)"));
    auto *fromRow = new QHBoxLayout;
    fromRow->addWidget(m_fromHost);
    fromRow->addWidget(m_fromImage);
    fromRow->addWidget(m_imagePath, 1);
    fromRow->addWidget(m_openImage);
    m_fromLabel = new QLabel(QStringLiteral("Источник:"));
    modes->addWidget(m_fromLabel, 0, 0);
    modes->addLayout(fromRow, 0, 1);
    m_toTargets = new QRadioButton(QStringLiteral("Перенести на машины"));
    m_toImage = new QRadioButton(QStringLiteral("Сохранить образ"));
    auto *toGroup = new QButtonGroup(page);
    toGroup->addButton(m_toTargets);
    toGroup->addButton(m_toImage);
    m_toTargets->setChecked(true);
    auto *toRow = new QHBoxLayout;
    toRow->addWidget(m_toTargets);
    toRow->addWidget(m_toImage);
    toRow->addStretch(1);
    m_toLabel = new QLabel(QStringLiteral("Действие:"));
    modes->addWidget(m_toLabel, 1, 0);
    modes->addLayout(toRow, 1, 1);
    m_saveRow = new QWidget;
    auto *saveLayout = new QGridLayout(m_saveRow);
    saveLayout->setContentsMargins(0, 0, 0, 0);
    m_savePath = new QLineEdit;
    m_savePath->setPlaceholderText(QStringLiteral("Файл образа на этом компьютере (*.dnoimg)"));
    m_browseSave = new QPushButton(QStringLiteral("Обзор…"));
    m_saveHint = new HintLabel;
    m_saveHint->setWordWrap(true);
    saveLayout->addWidget(new QLabel(QStringLiteral("Файл образа:")), 0, 0);
    saveLayout->addWidget(m_savePath, 0, 1);
    saveLayout->addWidget(m_browseSave, 0, 2);
    saveLayout->addWidget(m_saveHint, 1, 1, 1, 2);
    saveLayout->setColumnStretch(1, 1);
    modes->addWidget(m_saveRow, 2, 0, 1, 2);
    modes->setColumnStretch(1, 1);
    layout->addLayout(modes);

    m_sourceSplitter = new QSplitter(Qt::Horizontal);
    auto *left = new QWidget;
    m_sourceLeft = left;
    auto *leftLayout = new QVBoxLayout(left);
    leftLayout->setContentsMargins(0, 0, 0, 0);
    m_sourceSearch = new QLineEdit;
    m_sourceSearch->setPlaceholderText(QStringLiteral("Поиск хоста"));
    m_sourceSearch->setClearButtonEnabled(true);
    m_sourceTree = new DeviceTreeView;
    m_sourceTree->setReadOnly(true);
    leftLayout->addWidget(m_sourceSearch);
    leftLayout->addWidget(m_sourceTree, 1);
    connect(m_sourceSearch, &QLineEdit::textChanged, m_sourceTree, &DeviceTreeView::applyFilter);
    m_sourceSplitter->addWidget(left);

    auto *rightPane = new QWidget;
    auto *rightLayout = new QVBoxLayout(rightPane);
    rightLayout->setContentsMargins(0, 0, 0, 0);
    auto *head = new QHBoxLayout;
    m_sourceTitle = new QLabel;
    QFont bold = m_sourceTitle->font();
    bold.setBold(true);
    m_sourceTitle->setFont(bold);
    m_refresh = new QPushButton(QStringLiteral("Обновить"));
    m_refresh->setIcon(icons::icon(QStringLiteral("menu_refresh")));
    m_refresh->setProperty("dnoIconKey", QStringLiteral("menu_refresh"));
    m_refresh->setToolTip(QStringLiteral("Проанализировать разметку источника заново"));
    head->addWidget(m_sourceTitle, 1);
    head->addWidget(m_refresh);
    rightLayout->addLayout(head);
    m_sourceBar = new PartitionBarWidget;
    rightLayout->addWidget(m_sourceBar);
    m_parts = new QTreeWidget;
    m_parts->setColumnCount(PartColumnCount);
    m_parts->setHeaderLabels({QStringLiteral("Раздел"), QStringLiteral("ФС"), QStringLiteral("Метка"),
                              QStringLiteral("Точка монтирования"), QStringLiteral("Размер"), QStringLiteral("Занято"),
                              QStringLiteral("Способ чтения"), QStringLiteral("Состояние")});
    m_parts->setUniformRowHeights(true);
    m_parts->setAlternatingRowColors(true);
    rightLayout->addWidget(m_parts, 1);
    m_sourceHint = new HintLabel;
    m_sourceHint->setWordWrap(true);
    m_sourceHint->hide();
    rightLayout->addWidget(m_sourceHint);
    m_sourceSplitter->addWidget(rightPane);
    m_sourceSplitter->setStretchFactor(0, 2);
    m_sourceSplitter->setStretchFactor(1, 5);
    layout->addWidget(m_sourceSplitter, 1);

    m_sourceTimer = new QTimer(this);
    m_sourceTimer->setSingleShot(true);
    m_sourceTimer->setInterval(300);
    connect(m_sourceTimer, &QTimer::timeout, this, &CloneWizardDialog::sourceChanged);
    connect(m_refresh, &QPushButton::clicked, this, [this] {
        if (imageSource()) {
            if (!m_imagePath->text().isEmpty())
                openImage(m_imagePath->text());
        } else if (!sourceIid().isEmpty()) {
            startInspect({sourceIid()}, QStringLiteral("source"));
        }
    });
    connect(m_fromImage, &QRadioButton::toggled, this, &CloneWizardDialog::sourceModeChanged);
    connect(m_toImage, &QRadioButton::toggled, this, &CloneWizardDialog::sourceModeChanged);
    connect(m_openImage, &QPushButton::clicked, this, [this] { openImage(); });
    m_saveTimer = new QTimer(this);
    m_saveTimer->setSingleShot(true);
    m_saveTimer->setInterval(400);
    connect(m_saveTimer, &QTimer::timeout, this, &CloneWizardDialog::checkSaveFile);
    connect(m_savePath, &QLineEdit::textChanged, this, [this] {
        m_saveFileOk = false;
        m_saveHint->clear();
        m_saveTimer->start();
        updateNavigation();
    });
    connect(m_browseSave, &QPushButton::clicked, this, [this] {
        QString start = m_savePath->text().trimmed();
        if (start.isEmpty())
            start = m_settings->value(QStringLiteral("save_parent"), QDir::homePath()).toString();
        const QString file = QFileDialog::getSaveFileName(this, QStringLiteral("Файл образа"), start, imageFileFilter());
        if (!file.isEmpty())
            m_savePath->setText(QDir::toNativeSeparators(withImageSuffix(file)));
    });
    connect(m_parts, &QTreeWidget::itemChanged, this, [this](QTreeWidgetItem *item, int column) {
        if (m_planSyncing || column != PartNameColumn)
            return;
        const QString disk = item->data(PartNameColumn, DiskRole).toString();
        if (!disk.isEmpty()) {
            // Таблица перестраивается после обработки сигнала: элемент ещё нужен Qt.
            const QString wanted = item->checkState(PartNameColumn) == Qt::Checked ? disk : QString();
            QTimer::singleShot(0, this, [this, wanted] { setWholeDisk(wanted); });
            return;
        }
        const QString key = item->data(PartNameColumn, KeyRole).toString();
        if (key.isEmpty())
            return;
        if (item->checkState(PartNameColumn) == Qt::Checked)
            m_selected.insert(key, item->data(PartNameColumn, ChoiceRole).toBool());
        else
            m_selected.remove(key);
        m_plan = {};
        updateSourceSelection();
    });
    connect(m_sourceBar, &PartitionBarWidget::segmentClicked, this, [this](const QString &key) {
        QTreeWidgetItem *found = nullptr;
        for (QTreeWidgetItemIterator it(m_parts); *it && !found; ++it) {
            if ((*it)->data(PartNameColumn, KeyRole).toString() == key)
                found = *it;
        }
        if (!found)
            return;
        m_parts->setCurrentItem(found);
        if (found->flags() & Qt::ItemIsUserCheckable)
            found->setCheckState(PartNameColumn, found->checkState(PartNameColumn) == Qt::Checked ? Qt::Unchecked : Qt::Checked);
    });
    return page;
}

QWidget *CloneWizardDialog::buildTargetsPage()
{
    auto *page = new QWidget;
    auto *layout = new QVBoxLayout(page);
    layout->setContentsMargins(0, 0, 0, 0);
    auto *intro = new HintLabel(QStringLiteral("Отметьте машины-цели: их разметка анализируется сама, план раскладки "
                                               "строится по ней. «Анализировать заново» перечитывает разметку отмеченных "
                                               "целей (после ошибки или правки дисков). Действие и точку подключения строки "
                                               "можно поменять в ячейке, контекстное меню применяет выбор ко всем целям."));
    intro->setWordWrap(true);
    layout->addWidget(intro);
    m_targetSplitter = new QSplitter(Qt::Horizontal);
    auto *left = new QWidget;
    auto *leftLayout = new QVBoxLayout(left);
    leftLayout->setContentsMargins(0, 0, 0, 0);
    m_targetSearch = new QLineEdit;
    m_targetSearch->setPlaceholderText(QStringLiteral("Поиск хоста"));
    m_targetSearch->setClearButtonEnabled(true);
    m_targetTree = new DeviceTreeView;
    m_targetTree->setReadOnly(true);
    m_targetTree->setHeaderHidden(false);
    m_analyze = new QPushButton(QStringLiteral("Анализировать заново"));
    m_analyze->setToolTip(QStringLiteral("Заново получить разметку всех отмеченных целей. Новые цели анализируются сами, "
                                         "уже проанализированные повторно не опрашиваются"));
    m_analyze->setIcon(icons::icon(QStringLiteral("scan_analyze")));
    m_analyze->setProperty("dnoIconKey", QStringLiteral("scan_analyze"));
    leftLayout->addWidget(m_targetSearch);
    leftLayout->addWidget(m_targetTree, 1);
    leftLayout->addWidget(m_analyze);
    connect(m_targetSearch, &QLineEdit::textChanged, m_targetTree, &DeviceTreeView::applyFilter);
    connect(m_analyze, &QPushButton::clicked, this, [this] { startInspect(targetIids(), QStringLiteral("targets")); });
    m_targetSplitter->addWidget(left);

    auto *rightPane = new QWidget;
    auto *rightLayout = new QVBoxLayout(rightPane);
    rightLayout->setContentsMargins(0, 0, 0, 0);
    m_planTitle = new QLabel;
    QFont bold = m_planTitle->font();
    bold.setBold(true);
    m_planTitle->setFont(bold);
    rightLayout->addWidget(m_planTitle);
    // Две полосы: разметка цели сейчас и после переноса по плану.
    auto *nowLabel = new QLabel(QStringLiteral("Сейчас:"));
    auto *afterLabel = new QLabel(QStringLiteral("После переноса:"));
    m_currentBar = new PartitionBarWidget;
    m_planBar = new PartitionBarWidget;
    rightLayout->addWidget(nowLabel);
    rightLayout->addWidget(m_currentBar);
    rightLayout->addWidget(afterLabel);
    rightLayout->addWidget(m_planBar);
    m_planModel = new QStandardItemModel(this);
    m_planModel->setHorizontalHeaderLabels({QStringLiteral("Раздел источника"), QStringLiteral("Нужно"),
                                            QStringLiteral("Действие"), QStringLiteral("Раздел цели"),
                                            QStringLiteral("Размер"), QStringLiteral("Подключение"),
                                            QStringLiteral("Примечание")});
    // Где выполнить перенос: в системе цели или в DNO Recovery (корень и занятые разделы заменяются без
    // перезагрузок по одной, ядро ведёт перенос в Recovery и возвращает цель в систему).
    auto *modeRow = new QHBoxLayout;
    modeRow->addWidget(new QLabel(QStringLiteral("Выполнить:")));
    m_runMode = new QComboBox;
    m_runMode->addItem(QStringLiteral("В работающей системе"), QStringLiteral("system"));
    m_runMode->addItem(QStringLiteral("Заданием DNO Recovery (с перезагрузкой)"), QStringLiteral("recovery_job"));
    modeRow->addWidget(m_runMode);
    modeRow->addStretch(1);
    rightLayout->addLayout(modeRow);
    m_runModeHint = new HintLabel(QStringLiteral("Цель перезагружается в DNO Recovery: разделы системы там не подключены, "
                                                 "поэтому заменяется и корень. Recovery, которого на цели нет или который "
                                                 "устарел, ставится сам. После переноса цель возвращается в систему, при "
                                                 "ошибке Recovery остаётся ждать оператора."));
    m_runModeHint->setWordWrap(true);
    rightLayout->addWidget(m_runModeHint);
    connect(m_runMode, &QComboBox::currentIndexChanged, this, [this] {
        // Выбор с перезагрузкой или отключением на лету в Recovery не нужен: те же разделы заменяются как есть.
        const bool recovery = recoveryJobMode();
        for (auto &own : m_pins) {
            for (auto it = own.begin(); it != own.end(); ++it) {
                const QString kind = it.value().section(QLatin1Char(':'), 0, 0);
                if (recovery && (kind == QLatin1String("replace_live") || kind == QLatin1String("replace_reboot")))
                    it.value() = QStringLiteral("replace:") + it.value().section(QLatin1Char(':'), 1);
                else if (recovery && kind == QLatin1String("shrink_reboot"))
                    it.value() = QStringLiteral("shrink:") + it.value().section(QLatin1Char(':'), 1);
            }
        }
        applyRunMode();
        m_planTimer->start();
        updateNavigation();
    });
    // Диск целиком: диск цели (у каждой цели свой выбор) и лишнее место, как при восстановлении из образа.
    m_diskRow = new QWidget;
    auto *diskLayout = new QHBoxLayout(m_diskRow);
    diskLayout->setContentsMargins(0, 0, 0, 0);
    diskLayout->addWidget(new QLabel(QStringLiteral("Диск цели:")));
    m_targetDisk = new QComboBox;
    m_targetDisk->setToolTip(QStringLiteral("Диск выбранной цели, который размечается заново: все его разделы удаляются"));
    diskLayout->addWidget(m_targetDisk, 1);
    diskLayout->addWidget(new QLabel(QStringLiteral("Лишнее место:")));
    m_align = new QComboBox;
    m_align->addItem(QStringLiteral("Оставить свободным (разделы как на источнике)"), QStringLiteral("keep"));
    m_align->addItem(QStringLiteral("Растянуть последний раздел до конца диска"), QStringLiteral("last"));
    m_align->addItem(QStringLiteral("Распределить между разделами данных пропорционально"), QStringLiteral("spread"));
    m_align->setToolTip(QStringLiteral("Если диск цели больше диска источника. Растягиваются только разделы, файловая "
                                       "система которых создаётся заново: EFI, /boot, подкачка и копии образом "
                                       "остаются прежнего размера"));
    diskLayout->addWidget(m_align, 1);
    rightLayout->addWidget(m_diskRow);
    m_diskRow->hide();
    connect(m_targetDisk, &QComboBox::currentIndexChanged, this, [this] {
        if (!m_diskSyncing && !m_planIid.isEmpty())
            setTargetDisk(m_planIid, m_targetDisk->currentData().toString());
    });
    connect(m_align, &QComboBox::currentIndexChanged, this, [this] {
        if (!m_diskSyncing)
            m_planTimer->start();
    });
    m_reboot = new QCheckBox(QStringLiteral("Разрешить перезагрузку целей"));
    m_reboot->setToolTip(QStringLiteral("Сжатие системного ext4 (до загрузки системы) и замена занятых разделов вроде /var "
                                        "(при загрузке они не подключаются). Цель перезагружается до переноса, а после "
                                        "замены занятых разделов - ещё раз"));
    rightLayout->addWidget(m_reboot);
    connect(m_reboot, &QCheckBox::toggled, this, [this] {
        m_planTimer->start();
        updateNavigation();
    });
    m_planView = new QTreeView;
    m_planView->setModel(m_planModel);
    m_planView->setRootIsDecorated(false);
    m_planView->setUniformRowHeights(true);
    m_planView->setAlternatingRowColors(true);
    m_planView->setEditTriggers(QAbstractItemView::DoubleClicked | QAbstractItemView::EditKeyPressed);
    m_planView->setContextMenuPolicy(Qt::CustomContextMenu);
    rightLayout->addWidget(m_planView, 1);
    m_targetSplitter->addWidget(rightPane);
    m_targetSplitter->setStretchFactor(0, 2);
    m_targetSplitter->setStretchFactor(1, 5);
    layout->addWidget(m_targetSplitter, 1);

    auto *choice = new ComboBoxDelegate(ChoiceRole, [this](const QModelIndex &index) {
        QList<ComboBoxDelegate::Choice> out;
        for (const CloneChoice &item : choicesFor(m_planIid, index.data(KeyRole).toString())) {
            out.append({item.value, item.text, item.enabled, item.reason});
        }
        return out;
    }, m_planView);
    choice->setCellFilter([](const QModelIndex &index) {
        return index.column() == PlanActionColumn && (index.flags() & Qt::ItemIsEditable);
    });
    m_planView->setItemDelegateForColumn(PlanActionColumn, choice);
    choice->openOnClick(m_planView, [this] { return !m_running; });
    connect(m_planModel, &QStandardItemModel::itemChanged, this, [this](QStandardItem *item) {
        if (m_planSyncing || m_planIid.isEmpty())
            return;
        const QString key = item->data(KeyRole).toString();
        if (item->column() == PlanActionColumn)
            setPin(m_planIid, key, item->data(ChoiceRole).toString());
        else if (item->column() == PlanMountColumn)
            setPin(m_planIid, QStringLiteral("mount:") + key, item->text().trimmed());
    });
    connect(m_planView, &QWidget::customContextMenuRequested, this, &CloneWizardDialog::showPlanMenu);
    const auto selectRow = [this](const QString &key) {
        // Щелчок по разделу цели выбирает строку плана, которая его касается.
        const ClonePlanTarget *target = m_plan.target(m_planIid);
        QString wanted = key;
        if (target) {
            for (const ClonePlanRow &row : target->rows) {
                if (row.key != key && (row.device == key || row.shrink == key) && row.active())
                    wanted = row.key;
            }
        }
        for (int row = 0; row < m_planModel->rowCount(); ++row) {
            if (m_planModel->item(row)->data(KeyRole).toString() == wanted)
                m_planView->setCurrentIndex(m_planModel->index(row, PlanActionColumn));
        }
    };
    connect(m_planBar, &PartitionBarWidget::segmentClicked, this, selectRow);
    connect(m_currentBar, &PartitionBarWidget::segmentClicked, this, selectRow);
    connect(m_planView->selectionModel(), &QItemSelectionModel::currentChanged, this, [this](const QModelIndex &index) {
        if (m_plan.target(m_planIid) && m_inspects.contains(m_planIid))
            refreshPlanBars(index.siblingAtColumn(0).data(KeyRole).toString());
    });

    m_planTimer = new QTimer(this);
    m_planTimer->setSingleShot(true);
    m_planTimer->setInterval(400);
    connect(m_planTimer, &QTimer::timeout, this, &CloneWizardDialog::requestPlan);
    return page;
}

QWidget *CloneWizardDialog::buildOptionsPage()
{
    auto *page = new QWidget;
    auto *layout = new QVBoxLayout(page);
    layout->setContentsMargins(0, 0, 0, 0);

    // Пояснение сразу под флажком или радиокнопкой, с левого края её текста; между пунктами - отступ.
    const auto addOption = [](QVBoxLayout *box, QAbstractButton *button, const QString &text) {
        const bool radio = qobject_cast<QRadioButton *>(button);
        QStyle *style = button->style();
        const int indent = radio ? style->pixelMetric(QStyle::PM_ExclusiveIndicatorWidth, nullptr, button)
                                       + style->pixelMetric(QStyle::PM_RadioButtonLabelSpacing, nullptr, button)
                                 : style->pixelMetric(QStyle::PM_IndicatorWidth, nullptr, button)
                                       + style->pixelMetric(QStyle::PM_CheckBoxLabelSpacing, nullptr, button);
        auto *hint = new HintLabel(text);
        hint->setWordWrap(true);
        hint->setContentsMargins(indent, 0, 0, 0);
        if (box->count())
            box->addSpacing(8);
        box->addWidget(button);
        box->addSpacing(2);
        box->addWidget(hint);
        return hint;
    };

    // Путь данных и параметры передачи - две колонки одной высоты.
    auto *optionsRow = new QHBoxLayout;
    auto *path = new QGroupBox(QStringLiteral("Путь данных"));
    auto *pathLayout = new QVBoxLayout(path);
    pathLayout->setSpacing(0);
    m_relay = new QRadioButton(QStringLiteral("Через ядро"));
    m_direct = new QRadioButton(QStringLiteral("Напрямую с источника на цели"));
    auto *group = new QButtonGroup(page);
    group->addButton(m_relay);
    group->addButton(m_direct);
    m_relay->setChecked(true);
    addOption(pathLayout, m_relay,
              QStringLiteral("Поток источника идёт через этот компьютер: работает всегда, но нагружает его сеть."));
    addOption(pathLayout, m_direct,
              QStringLiteral("Источник отдаёт поток сам по временному ключу SSH, который действует только во время "
                             "переноса и только с адреса источника. Цель, к которой источник не подключится, "
                             "получит поток через ядро."));
    pathLayout->addStretch(1);
    optionsRow->addWidget(path, 1);
    m_pathGroup = path;

    auto *transfer = new QGroupBox(QStringLiteral("Передача"));
    auto *transferLayout = new QVBoxLayout(transfer);
    transferLayout->setSpacing(0);
    // Параметры переноса на цели (при сохранении образа скрыты).
    m_targetOptions = new QWidget;
    auto *targetLayout = new QVBoxLayout(m_targetOptions);
    targetLayout->setContentsMargins(0, 0, 0, 0);
    targetLayout->setSpacing(0);
    // Ползунок числа целей волны и его значение справа.
    auto *parallelRow = new QHBoxLayout;
    m_parallel = new QSlider(Qt::Horizontal);
    m_parallel->setRange(1, ParallelMax);
    m_parallel->setPageStep(4);
    m_parallelValue = new QLabel;
    m_parallelValue->setMinimumWidth(fontMetrics().horizontalAdvance(QStringLiteral("888")));
    m_parallelValue->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    connect(m_parallel, &QSlider::valueChanged, this, [this](int value) { m_parallelValue->setNum(value); });
    m_parallel->setValue(4);
    m_parallelValue->setNum(4);
    parallelRow->setSpacing(10);
    parallelRow->addWidget(new QLabel(QStringLiteral("Одновременно целей:")));
    parallelRow->addWidget(m_parallel, 1);
    parallelRow->addWidget(m_parallelValue);
    targetLayout->addLayout(parallelRow);
    targetLayout->addSpacing(2);
    auto *parallelHint = new HintLabel(QStringLiteral("Цели идут волнами: источник читается один раз на волну, поток "
                                                      "раздаётся всем целям волны. Меньше целей - меньше нагрузка на сеть."));
    parallelHint->setWordWrap(true);
    targetLayout->addWidget(parallelHint);
    m_screen = new QCheckBox(QStringLiteral("Показывать ход на экране целей"));
    addOption(targetLayout, m_screen,
              QStringLiteral("Экран каждой цели переключается на текстовую консоль с этапами и объёмом принятого; "
                             "через 20 с после итога возвращается прежний экран. Работающие за целью на время "
                             "переноса видят консоль."));
    transferLayout->addWidget(m_targetOptions);
    m_compress = new QCheckBox(QStringLiteral("Сжимать поток"));
    m_compress->setChecked(true);
    m_compressHint = addOption(transferLayout, m_compress, QString());
    transferLayout->addStretch(1);
    optionsRow->addWidget(transfer, 1);
    layout->addLayout(optionsRow);

    // Сводка: что произойдёт с каждой целью.
    auto *summaryBox = new QGroupBox(QStringLiteral("Что будет сделано"));
    auto *summaryLayout = new QVBoxLayout(summaryBox);
    m_summary = new QTextBrowser;
    m_summary->setOpenLinks(false);
    // Текст прямо в рамке группы, без второй рамки и своего фона.
    m_summary->setFrameShape(QFrame::NoFrame);
    m_summary->setStyleSheet(QStringLiteral("QTextBrowser { background: transparent; border: none; }"));
    m_summary->viewport()->setAutoFillBackground(false);
    // Плотная сводка: без пустых строк между абзацами и с узким отступом списков.
    m_summary->document()->setDefaultStyleSheet(
        QStringLiteral("p { margin-top: 0px; margin-bottom: 4px; } "
                       "ul { margin-top: 0px; margin-bottom: 10px; }"));
    m_summary->document()->setIndentWidth(fontMetrics().horizontalAdvance(QStringLiteral("MM")));
    m_summary->document()->setDocumentMargin(2);
    summaryLayout->addWidget(m_summary);
    layout->addWidget(summaryBox, 1);
    auto *confirmRow = new QHBoxLayout;
    m_confirm = new QCheckBox(QStringLiteral("Я понимаю, что данные заменяемых разделов будут уничтожены"));
    m_dryRun = new QPushButton(QStringLiteral("Проверить без изменений"));
    m_dryRun->setToolTip(QStringLiteral("Повторный анализ целей и проверка плана: команды разметки попадут в журнал, "
                                        "на хостах ничего не меняется"));
    confirmRow->addWidget(m_confirm, 1);
    confirmRow->addWidget(m_dryRun);
    layout->addLayout(confirmRow);
    connect(m_confirm, &QCheckBox::toggled, this, &CloneWizardDialog::updateNavigation);
    connect(m_dryRun, &QPushButton::clicked, this, [this] {
        if (startRun(QStringLiteral("dry_run")))
            setPage(RunPage);
    });
    return page;
}

QWidget *CloneWizardDialog::buildRunPage()
{
    auto *page = new QWidget;
    auto *layout = new QVBoxLayout(page);
    layout->setContentsMargins(0, 0, 0, 0);
    auto *head = new QHBoxLayout;
    m_runStatus = new QLabel(QStringLiteral("Перенос не запускался"));
    m_runProgress = new FlowProgressBar(m_animator);
    m_runProgress->setRange(0, 1000);
    m_runProgress->setValue(0);
    m_runProgress->setFormat(QStringLiteral("%p%"));
    m_runProgress->setMinimumWidth(260);
    m_abort = new QPushButton(QStringLiteral("Прервать"));
    m_abort->setIcon(icons::icon(QStringLiteral("menu_abort")));
    m_abort->setProperty("dnoIconKey", QStringLiteral("menu_abort"));
    m_abort->setEnabled(false);
    head->addWidget(m_runStatus, 1);
    head->addWidget(m_runProgress);
    head->addWidget(m_abort);
    layout->addLayout(head);
    m_runSplitter = new QSplitter(Qt::Vertical);
    m_runTree = new QTreeWidget;
    m_runTree->setColumnCount(RunColumnCount);
    m_runTree->setHeaderLabels({QStringLiteral("Хост"), QStringLiteral("Этап"), QStringLiteral("Ход"),
                                QStringLiteral("Передано"), QStringLiteral("Скорость"), QStringLiteral("Осталось"),
                                QStringLiteral("Итог")});
    m_runTree->setUniformRowHeights(true);
    m_runTree->setItemDelegateForColumn(RunProgressColumn,
                                        new FlowProgressDelegate(ProgressRole, FlowRole, m_animator, m_runTree));
    m_runSplitter->addWidget(m_runTree);
    m_log = new QPlainTextEdit;
    m_log->setReadOnly(true);
    m_log->setPlaceholderText(QStringLiteral("Журнал"));
    m_runSplitter->addWidget(m_log);
    m_runSplitter->setStretchFactor(0, 3);
    m_runSplitter->setStretchFactor(1, 1);
    layout->addWidget(m_runSplitter, 1);
    connect(m_abort, &QPushButton::clicked, this, &CloneWizardDialog::abortRun);
    connect(m_animator, &FlowAnimator::ticked, m_runTree->viewport(), [this] { m_runTree->viewport()->update(); });
    return page;
}

void CloneWizardDialog::buildTargetColumns()
{
    QStandardItemModel *model = m_targetTree->treeModel();
    // Одна колонка: состояние анализа и плана цели - в подсказке хоста (ошибка - цветом) и в заголовке плана.
    model->setColumnCount(1);
    model->setHorizontalHeaderItem(TargetHostColumn, new QStandardItem(QStringLiteral("Хосты")));
}

// --- Состояние окна -----------------------------------------------------------------------------

void CloneWizardDialog::restoreState()
{
    const QByteArray geometry = m_settings->value(QStringLiteral("geometry")).toByteArray();
    if (!geometry.isEmpty())
        restoreGeometry(geometry);
    const auto splitter = [this](QSplitter *target, const char *key) {
        const QByteArray state = m_settings->value(QLatin1String(key)).toByteArray();
        if (!state.isEmpty())
            target->restoreState(state);
    };
    splitter(m_sourceSplitter, "source_splitter");
    splitter(m_targetSplitter, "target_splitter");
    splitter(m_runSplitter, "run_splitter");
    m_parts->header()->resizeSection(PartNameColumn, 150);
    m_parts->header()->resizeSection(PartMountColumn, 150);
    m_planView->header()->resizeSection(PlanSourceColumn, 190);
    m_planView->header()->resizeSection(PlanActionColumn, 250);
    m_runTree->header()->resizeSection(RunHostColumn, 220);
    m_runTree->header()->resizeSection(RunPhaseColumn, 200);
    m_runTree->header()->resizeSection(RunProgressColumn, 160);
    const QByteArray plan = m_settings->value(QStringLiteral("plan_header")).toByteArray();
    if (!plan.isEmpty())
        m_planView->header()->restoreState(plan);
    if (m_settings->value(QStringLiteral("transport")).toString() == QLatin1String("direct"))
        m_direct->setChecked(true);
    m_parallel->setValue(std::clamp(m_settings->value(QStringLiteral("parallel"), 4).toInt(), 1, int(ParallelMax)));
    m_screen->setChecked(m_settings->value(QStringLiteral("screen"), false).toBool());
    m_compress->setChecked(m_settings->value(QStringLiteral("compression"), QStringLiteral("auto")).toString() != QLatin1String("off"));
    // Режим ставится последним: в Recovery путь данных - только через ядро, а сохранённый выбор пути остаётся.
    m_align->setCurrentIndex(std::max(0, m_align->findData(m_settings->value(QStringLiteral("disk_align"),
                                                                               QStringLiteral("keep")).toString())));
    const bool directSaved = m_direct->isChecked();
    const bool screenSaved = m_screen->isChecked();
    m_runMode->setCurrentIndex(std::max(0, m_runMode->findData(m_settings->value(QStringLiteral("run_mode"),
                                                                                    QStringLiteral("system")).toString())));
    applyRunMode();
    if (!recoveryJobMode()) {
        m_direct->setChecked(directSaved);
        m_screen->setChecked(screenSaved);
    }
}

void CloneWizardDialog::setVariant(Variant variant)
{
    m_variant = variant;
    const bool fixed = variant != AnyVariant;
    if (fixed) {
        (variant == ImageToHosts ? m_fromImage : m_fromHost)->setChecked(true);
        (variant == HostToImage ? m_toImage : m_toTargets)->setChecked(true);
    }
    // Заданный вариант: выбора источника и действия нет, у образа остаётся строка «Образ:» с кнопкой.
    m_fromHost->setVisible(!fixed);
    m_fromImage->setVisible(!fixed);
    m_toTargets->setVisible(!fixed);
    m_toImage->setVisible(!fixed);
    m_toLabel->setVisible(!fixed);
    m_fromLabel->setVisible(!fixed || variant == ImageToHosts);
    m_fromLabel->setText(variant == ImageToHosts ? QStringLiteral("Образ:") : QStringLiteral("Источник:"));
    switch (variant) {
    case HostToHosts:
        m_sourceIntro->setText(QStringLiteral("Выберите хост-источник (его разметка будет проанализирована) и отметьте "
                                              "разделы, которые нужно перенести на машины-цели. Недоступные разделы "
                                              "показаны с причиной."));
        break;
    case HostToImage:
        m_sourceIntro->setText(QStringLiteral("Выберите хост-источник, отметьте разделы и укажите файл образа на этом "
                                              "компьютере. Недоступные разделы показаны с причиной."));
        break;
    case ImageToHosts:
        m_sourceIntro->setText(QStringLiteral("Откройте файл образа, сохранённого этим мастером, и отметьте разделы, "
                                              "которые нужно перенести на машины-цели."));
        break;
    case AnyVariant:
        break;
    }
    setPage(currentPage());
}

void CloneWizardDialog::setEmbedded()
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
    // Кнопки шагов - у окна-владельца (navigationChanged), строку состояния оно забирает к себе.
    m_back->hide();
    m_next->hide();
    m_next->setDefault(false);
    m_close->hide();
}

void CloneWizardDialog::saveState()
{
    if (!m_embedded)
        m_settings->setValue(QStringLiteral("geometry"), saveGeometry());
    m_settings->setValue(QStringLiteral("source_splitter"), m_sourceSplitter->saveState());
    m_settings->setValue(QStringLiteral("target_splitter"), m_targetSplitter->saveState());
    m_settings->setValue(QStringLiteral("run_splitter"), m_runSplitter->saveState());
    m_settings->setValue(QStringLiteral("plan_header"), m_planView->header()->saveState());
    m_settings->setValue(QStringLiteral("run_mode"), m_runMode->currentData().toString());
    m_settings->setValue(QStringLiteral("disk_align"), m_align->currentData().toString());
    // В режиме Recovery путь данных и экран выключены: сохраняется прежний выбор для работы в системе.
    if (!recoveryJobMode()) {
        m_settings->setValue(QStringLiteral("transport"), m_direct->isChecked() ? QStringLiteral("direct") : QStringLiteral("relay"));
        m_settings->setValue(QStringLiteral("screen"), m_screen->isChecked());
    }
    m_settings->setValue(QStringLiteral("parallel"), m_parallel->value());
    m_settings->setValue(QStringLiteral("compression"), m_compress->isChecked() ? QStringLiteral("auto") : QStringLiteral("off"));
}

bool CloneWizardDialog::confirmClose()
{
    if (m_closing)
        return false;
    if (!m_running || m_runAction == QLatin1String("inspect") || qApp->property("dnoQuitting").toBool())
        return true;
    return QMessageBox::question(this, QStringLiteral("Клонирование разделов"),
                                 QStringLiteral("Перенос ещё идёт. Прервать его и закрыть окно?"),
                                 QMessageBox::Yes | QMessageBox::No, QMessageBox::No) == QMessageBox::Yes;
}

void CloneWizardDialog::reject()
{
    if (!confirmClose())
        return;
    m_closing = true;
    abortRun();
    setRunning(false);
    saveState();
    m_closing = false;
    QDialog::reject();
}

void CloneWizardDialog::closeEvent(QCloseEvent *event)
{
    if (!confirmClose()) {
        event->ignore();
        return;
    }
    m_closing = true;
    abortRun();
    setRunning(false);
    saveState();
    m_closing = false;
    event->accept();
}

// --- Шаги ------------------------------------------------------------------------------------------

int CloneWizardDialog::currentPage() const
{
    return m_stack->currentIndex();
}

void CloneWizardDialog::setPage(int page)
{
    page = std::clamp(page, 0, PageCount - 1);
    m_stack->setCurrentIndex(page);
    static const QStringList titles{QStringLiteral("Источник"), QStringLiteral("Цели и план"),
                                    QStringLiteral("Параметры"), QStringLiteral("Выполнение")};
    // Сохранение образа идёт без шага целей.
    const bool save = saveMode();
    const int step = save && page > TargetsPage ? page : page + 1;
    setWindowTitle(QStringLiteral("Клонирование разделов: шаг %1 из %2, %3")
                       .arg(step).arg(save ? PageCount - 1 : PageCount).arg(titles.value(page)));
    m_pathGroup->setVisible(!save);
    m_targetOptions->setVisible(!save);
    m_confirm->setVisible(!save);
    m_dryRun->setVisible(!save);
    m_compress->setText(save ? QStringLiteral("Сжимать файлы образа") : QStringLiteral("Сжимать поток"));
    m_compressHint->setText(save ? QStringLiteral("zstd, если он есть на источнике, иначе gzip.")
                                 : QStringLiteral("zstd или gzip, если они есть на всех хостах волны."));
    applyRunMode();
    if (page == TargetsPage) {
        refreshTargets();
        if (m_plan.hash.isEmpty())
            m_planTimer->start();
    } else if (page == OptionsPage) {
        refreshSummary();
    }
    updateNavigation();
}

bool CloneWizardDialog::canGoNext() const
{
    if (m_running)
        return false;
    const auto planReady = [this] {
        if (m_plan.hash.isEmpty())
            return false;
        const QStringList targets = plannedTargetIids();
        if (targets.isEmpty() || targets.size() != m_plan.targets.size())
            return false;
        bool any = false;
        for (const QString &iid : targets) {
            const ClonePlanTarget *target = m_plan.target(iid);
            if (!target)
                return false;
            any = any || target->okRows > 0;
        }
        return any;
    };
    const bool sourceReady = !sourceIid().isEmpty() && m_inspects.contains(sourceIid()) && !m_selected.isEmpty();
    const bool saveReady = m_saveFileOk && !m_savePath->text().trimmed().isEmpty()
                           && std::any_of(m_selected.constBegin(), m_selected.constEnd(), [](bool swap) { return !swap; });
    switch (currentPage()) {
    case SourcePage:
        return sourceReady && (!saveMode() || saveReady);
    case TargetsPage:
        return planReady();
    case OptionsPage:
        return saveMode() ? sourceReady && saveReady : planReady() && m_confirm->isChecked();
    default:
        return false;
    }
}

void CloneWizardDialog::updateNavigation()
{
    const int page = currentPage();
    m_back->setEnabled(page > SourcePage && !m_running);
    m_next->setVisible(!m_embedded && page != RunPage);
    m_next->setText(page != OptionsPage ? QStringLiteral("Далее >")
                    : saveMode()        ? QStringLiteral("Сохранить образ")
                                        : QStringLiteral("Клонировать"));
    m_next->setEnabled(canGoNext());
    m_analyze->setEnabled(!m_running && !targetIids().isEmpty());
    m_refresh->setEnabled(!m_running && !sourceIid().isEmpty());
    m_fromHost->setEnabled(!m_running);
    m_fromImage->setEnabled(!m_running);
    m_openImage->setEnabled(!m_running && imageSource());
    m_toTargets->setEnabled(!m_running);
    m_toImage->setEnabled(!m_running && !imageSource());
    m_dryRun->setEnabled(!m_running && !m_plan.hash.isEmpty());
    m_runMode->setEnabled(!m_running);
    emit navigationChanged();
}

void CloneWizardDialog::goNext()
{
    if (!canGoNext())
        return;
    if (currentPage() == OptionsPage) {
        if (!saveMode())
            cloneClicked();
        else if (startSave())
            setPage(RunPage);
        return;
    }
    if (currentPage() == TargetsPage)
        m_confirm->setChecked(false);
    setPage(currentPage() == SourcePage && saveMode() ? OptionsPage : currentPage() + 1);
}

void CloneWizardDialog::goBack()
{
    if (m_running || currentPage() == SourcePage)
        return;
    if (currentPage() == OptionsPage && saveMode())
        setPage(SourcePage);
    else
        setPage(currentPage() == RunPage ? OptionsPage : currentPage() - 1);
}

// --- Источник --------------------------------------------------------------------------------------

QString CloneWizardDialog::sourceIid() const
{
    return imageSource() ? m_imageId : m_sourceTree->singleCheckedIid();
}

bool CloneWizardDialog::imageSource() const
{
    return m_fromImage && m_fromImage->isChecked();
}

bool CloneWizardDialog::saveMode() const
{
    return !imageSource() && m_toImage && m_toImage->isChecked();
}

void CloneWizardDialog::sourceModeChanged()
{
    if (imageSource() && m_toImage->isChecked())
        m_toTargets->setChecked(true);
    m_sourceLeft->setVisible(!imageSource());
    m_imagePath->setVisible(imageSource());
    m_openImage->setVisible(imageSource());
    m_saveRow->setVisible(saveMode());
    suggestSaveFile();
    if (saveMode() && !m_savePath->text().trimmed().isEmpty() && !m_saveFileOk)
        m_saveTimer->start();
    sourceChanged();
    refreshSource();
    if (imageSource() && m_imageId.isEmpty() && !m_running)
        m_status->setText(QStringLiteral("Откройте образ"));
}

void CloneWizardDialog::openImage(const QString &path)
{
    QString file = path;
    if (file.isEmpty()) {
        const QString start = m_settings->value(QStringLiteral("image_dir"), QDir::homePath()).toString();
        file = QFileDialog::getOpenFileName(this, QStringLiteral("Открыть образ"), start, imageFileFilter());
        if (file.isEmpty())
            return;
        file = QDir::toNativeSeparators(file);
    }
    m_status->setText(QStringLiteral("Открытие образа…"));
    m_connection->request("POST", QStringLiteral("/clone/images/open"), QJsonObject{{QStringLiteral("path"), file}}, {},
                          this, [this, file](const ApiResult &result) {
                              if (!result.ok) {
                                  m_status->setText(QStringLiteral("Образ не открыт: %1").arg(result.message));
                                  QMessageBox::warning(this, QStringLiteral("Открыть образ"),
                                                       QStringLiteral("Образ не открыт: %1").arg(result.message));
                                  return;
                              }
                              m_settings->setValue(QStringLiteral("image_dir"), QFileInfo(file).absolutePath());
                              applyImage(result.object());
                          });
}

void CloneWizardDialog::applyImage(const QJsonObject &summary)
{
    const QString id = str(summary, "id");
    if (id.isEmpty())
        return;
    const QString name = str(summary, "name");
    const QString host = str(summary.value(QStringLiteral("source")).toObject(), "name");
    m_imageId = id;
    m_imagePath->setText(str(summary, "path"));
    m_names.insert(id, host.isEmpty() ? QStringLiteral("Образ «%1»").arg(name)
                                      : QStringLiteral("Образ «%1» с %2").arg(name, host));
    m_inspects.insert(id, parseCloneInspect(summary.value(QStringLiteral("inspect")).toObject()));
    m_inspectErrors.remove(id);
    if (!m_fromImage->isChecked()) {
        m_fromImage->setChecked(true);  // sourceModeChanged покажет образ
    } else {
        sourceChanged();
        refreshSource();
    }
    m_status->setText(QStringLiteral("Образ открыт: разделов %1, %2")
                          .arg(summary.value(QStringLiteral("partitions")).toInt())
                          .arg(cloneSizeText(qint64(summary.value(QStringLiteral("bytes")).toDouble()))));
}

QString CloneWizardDialog::imageFileFilter()
{
    return QStringLiteral("Образы разделов (*.dnoimg);;Все файлы (*)");
}

QString CloneWizardDialog::withImageSuffix(const QString &path)
{
    // Имя без расширения получает .dnoimg: иначе окно открытия образа его не покажет.
    return path.isEmpty() || !QFileInfo(path).suffix().isEmpty() ? path : path + QStringLiteral(".dnoimg");
}

void CloneWizardDialog::suggestSaveFile()
{
    // Имя файла по хосту, разделам и времени; имя, введённое вручную, не трогается.
    if (!saveMode() || m_running || !m_inspects.contains(m_shownSource) || m_selected.isEmpty())
        return;
    const QString current = m_savePath->text().trimmed();
    if (!current.isEmpty() && current != m_saveAuto)
        return;
    const CloneInspect &inspect = m_inspects[m_shownSource];
    QList<CloneImagePart> parts;
    for (const QString &key : selectedPartitions()) {
        if (const ClonePartition *part = inspect.partition(key))
            parts.append({part->path, part->fstype, part->label, part->mountpoints.value(0, part->fstabMount)});
    }
    const QString dir = current.isEmpty() ? m_settings->value(QStringLiteral("save_parent"), QDir::homePath()).toString()
                                          : QFileInfo(current).absolutePath();
    const QString host = m_names.value(m_shownSource, inspect.hostname);
    m_saveAuto = QDir::toNativeSeparators(QDir(dir).filePath(cloneImageFileName(host, parts, QDateTime::currentDateTime())));
    m_savePath->setText(m_saveAuto);
}

QString CloneWizardDialog::saveFilePath() const
{
    return withImageSuffix(m_savePath->text().trimmed());
}

void CloneWizardDialog::checkSaveFile()
{
    const QString path = saveFilePath();
    if (path.isEmpty() || !saveMode())
        return;
    const int seq = ++m_saveCheckSeq;
    m_connection->request("POST", QStringLiteral("/clone/images/check"), QJsonObject{{QStringLiteral("path"), path}}, {},
                          this, [this, seq, path](const ApiResult &result) {
                              if (seq != m_saveCheckSeq)
                                  return;
                              if (!result.ok) {
                                  setSaveFileState(false, result.message, true);
                                  return;
                              }
                              const QJsonObject state = result.object();
                              const bool ok = state.value(QStringLiteral("ok")).toBool();
                              setSaveFileState(ok, !ok ? str(state, "reason")
                                                   : state.value(QStringLiteral("exists")).toBool()
                                                       ? QStringLiteral("Прежний образ в этом файле будет заменён, когда новый сохранится")
                                                       : QStringLiteral("Будет создан файл %1").arg(path),
                                               !ok);
                          });
}

void CloneWizardDialog::setSaveFileState(bool ok, const QString &text, bool error)
{
    m_saveFileOk = ok;
    m_saveHint->setText(error ? QStringLiteral("<span style='color:#d93025'>%1</span>").arg(text.toHtmlEscaped())
                              : text.toHtmlEscaped());
    updateNavigation();
}

QString CloneWizardDialog::hostName(const QString &iid) const
{
    return m_names.value(iid, iid);
}

void CloneWizardDialog::sourceChanged()
{
    const QString iid = sourceIid();
    if (iid == m_shownSource)
        return;
    if (m_running) {
        // Анализ идёт: выбор применится после него.
        m_sourceTimer->start();
        return;
    }
    m_shownSource = iid;
    m_selected.clear();
    m_wholeDisk.clear();
    m_plan = {};
    refreshSource();
    refreshTargets();
    if (!iid.isEmpty() && !m_inspects.contains(iid) && !iid.startsWith(QLatin1String("image:")))
        startInspect({iid}, QStringLiteral("source"));
}

QStringList CloneWizardDialog::selectedPartitions() const
{
    QStringList keys = m_selected.keys();
    std::sort(keys.begin(), keys.end());
    return keys;
}

void CloneWizardDialog::setPartitionSelected(const QString &key, bool selected)
{
    QTreeWidgetItem *found = nullptr;
    for (QTreeWidgetItemIterator it(m_parts); *it && !found; ++it) {
        if ((*it)->data(PartNameColumn, KeyRole).toString() == key && ((*it)->flags() & Qt::ItemIsUserCheckable))
            found = *it;
    }
    if (found)
        found->setCheckState(PartNameColumn, selected ? Qt::Checked : Qt::Unchecked);
}

void CloneWizardDialog::updateSourceSelection()
{
    // Полоса и предупреждения выбранных разделов; таблица не перестраивается.
    m_sourceHint->hide();
    if (!m_inspects.contains(m_shownSource)) {
        updateNavigation();
        return;
    }
    const CloneInspect &inspect = m_inspects[m_shownSource];
    QStringList hints;
    QSet<QString> selected;
    for (auto it = m_selected.constBegin(); it != m_selected.constEnd(); ++it) {
        selected.insert(it.key());
        if (const ClonePartition *part = inspect.partition(it.key())) {
            for (const QString &warning : part->warnings)
                hints.append(QStringLiteral("%1: %2").arg(part->path, warning));
        }
    }
    hints.sort();
    hints += inspect.warnings;
    if (!hints.isEmpty()) {
        m_sourceHint->setText(hints.join(QLatin1Char('\n')));
        m_sourceHint->show();
    }
    m_sourceBar->setDisks(cloneSourceBars(inspect, selected));
    suggestSaveFile();
    if (!m_running && currentPage() == SourcePage)
        m_status->setText(m_selected.isEmpty() ? QStringLiteral("Отметьте разделы для переноса")
                                               : QStringLiteral("Выбрано разделов: %1").arg(m_selected.size()));
    updateNavigation();
}

void CloneWizardDialog::refreshSource()
{
    const QString iid = m_shownSource;
    m_planSyncing = true;
    m_parts->clear();
    m_sourceHint->hide();
    if (iid.isEmpty()) {
        m_sourceTitle->setText(QStringLiteral("Источник не выбран"));
        m_sourceBar->setDisks({});
        m_sourceBar->setPlaceholder(imageSource() ? QStringLiteral("Откройте образ кнопкой «Открыть образ…»")
                                                  : QStringLiteral("Отметьте хост-источник в дереве слева"));
        m_planSyncing = false;
        updateNavigation();
        return;
    }
    m_sourceTitle->setText(imageSource() ? hostName(iid) : QStringLiteral("Источник: %1").arg(hostName(iid)));
    if (!m_inspects.contains(iid)) {
        m_sourceBar->setDisks({});
        m_sourceBar->setPlaceholder(m_inspectErrors.contains(iid)
                                        ? QStringLiteral("Анализ не удался: %1").arg(m_inspectErrors.value(iid))
                                        : QStringLiteral("Анализ разметки…"));
        m_planSyncing = false;
        updateNavigation();
        return;
    }
    const CloneInspect &inspect = m_inspects[iid];
    if (!m_wholeDisk.isEmpty()) {
        // Диск целиком: переносятся все читаемые разделы диска и подкачка (по свежему анализу).
        m_selected.clear();
        bool found = false;
        for (const CloneDisk &disk : inspect.disks) {
            if (disk.path != m_wholeDisk)
                continue;
            found = true;
            for (const ClonePartition &part : disk.partitions) {
                if (part.available || part.swap)
                    m_selected.insert(part.key, part.swap);
            }
        }
        if (!found)
            m_wholeDisk.clear();
    }
    if (!inspect.hostname.isEmpty() && !imageSource())
        m_sourceTitle->setText(QStringLiteral("Источник: %1 (%2)").arg(hostName(iid), inspect.hostname));
    const QColor disabled = palette().color(QPalette::Disabled, QPalette::Text);
    for (const CloneDisk &disk : inspect.disks) {
        auto *top = new QTreeWidgetItem(m_parts);
        top->setText(PartNameColumn, disk.path);
        top->setText(PartSizeColumn, cloneSizeText(disk.size));
        top->setText(PartFsColumn, disk.table == QLatin1String("gpt") ? QStringLiteral("GPT")
                                   : disk.table == QLatin1String("dos") ? QStringLiteral("MBR") : QString());
        top->setText(PartStateColumn, disk.usable ? disk.model : disk.reason);
        QFont font = top->font(PartNameColumn);
        font.setBold(true);
        top->setFont(PartNameColumn, font);
        top->setFlags(Qt::ItemIsEnabled);
        top->setData(PartNameColumn, DiskRole, disk.path);
        // Диск целиком: таблица GPT или MBR с читаемыми разделами; у образа - диск, сохранённый целиком.
        const bool anyAvailable = std::any_of(disk.partitions.cbegin(), disk.partitions.cend(),
                                              [](const ClonePartition &part) { return part.available; });
        const bool wholeOk = imageSource() ? disk.whole
                                           : anyAvailable && (disk.table == QLatin1String("gpt") || disk.table == QLatin1String("dos"));
        if (wholeOk) {
            top->setFlags(Qt::ItemIsEnabled | Qt::ItemIsUserCheckable);
            top->setCheckState(PartNameColumn, m_wholeDisk == disk.path ? Qt::Checked : Qt::Unchecked);
            top->setToolTip(PartNameColumn, QStringLiteral("Отметьте диск, чтобы перенести его целиком: на диске цели "
                                                           "создаётся та же таблица разделов, разделы встают на прежние "
                                                           "места, прежние разделы диска цели удаляются"));
        }
        for (const ClonePartition &part : disk.partitions) {
            auto *item = new QTreeWidgetItem(top);
            item->setText(PartNameColumn, part.path);
            item->setText(PartFsColumn, part.swap ? QStringLiteral("swap") : part.fstype);
            item->setText(PartLabelColumn, part.label.isEmpty() ? part.partlabel : part.label);
            item->setText(PartMountColumn, part.mountpoints.isEmpty()
                                               ? (part.fstabMount.isEmpty() ? QString() : QStringLiteral("(fstab) %1").arg(part.fstabMount))
                                               : part.mountpoints.join(QStringLiteral(", ")));
            item->setText(PartSizeColumn, cloneSizeText(part.size));
            item->setText(PartUsedColumn, cloneSizeText(part.used));
            item->setData(PartNameColumn, KeyRole, part.key);
            item->setData(PartNameColumn, ChoiceRole, part.swap);
            Qt::ItemFlags flags = Qt::ItemIsEnabled | Qt::ItemIsSelectable;
            if (part.available || part.swap) {
                // Диск целиком: разделы отмечены самим диском.
                if (m_wholeDisk.isEmpty())
                    flags |= Qt::ItemIsUserCheckable;
                item->setFlags(flags);
                item->setCheckState(PartNameColumn, m_selected.contains(part.key) ? Qt::Checked : Qt::Unchecked);
                item->setText(PartMethodColumn, part.swap ? QString() : cloneMethodText(part.method));
                const QString state = part.swap ? QStringLiteral("Создать на целях swap того же размера")
                                      : part.warnings.isEmpty() ? QStringLiteral("Доступен") : part.warnings.join(QStringLiteral("; "));
                item->setText(PartStateColumn, state);
                item->setToolTip(PartStateColumn, state);
            } else {
                item->setFlags(flags);
                item->setText(PartStateColumn, part.reason);
                item->setToolTip(PartStateColumn, part.reason);
                for (int column = 0; column < PartColumnCount; ++column)
                    item->setForeground(column, disabled);
            }
        }
        top->setExpanded(true);
    }
    m_planSyncing = false;
    updateSourceSelection();
}

// --- Цели и план -----------------------------------------------------------------------------------

QStringList CloneWizardDialog::targetIids() const
{
    QStringList out;
    const QString source = sourceIid();
    for (const CheckedHost &host : m_targetTree->checkedHosts()) {
        if (host.iid != source && !host.iid.isEmpty() && nodeOfRef(host.iid).isEmpty())
            out.append(host.iid);
    }
    return out;
}

QStringList CloneWizardDialog::plannedTargetIids() const
{
    QStringList out = targetIids();
    out.removeIf([this](const QString &iid) { return m_inspectErrors.contains(iid); });
    return out;
}

void CloneWizardDialog::setTargetStatus(const QString &iid, int part, const QString &text, const QString &, bool)
{
    // Ход анализа (очередь, этап) - временный текст; ошибки, итоги анализа и плана берутся из данных окна.
    if (part == InspectStatus)
        m_targetPhase.insert(iid, text);
    updateTargetHost(iid);
}

QIcon CloneWizardDialog::targetStatusIcon(const QString &monitor, int badge)
{
    return badgedIcon(monitor, badge);
}

QPair<QString, QIcon> CloneWizardDialog::targetIcon(const QString &iid)
{
    QString monitor;
    int badge = NoBadge;
    QStringList lines;
    bool error = false;
    describeTarget(iid, &monitor, &badge, &lines, &error);
    const QString key = QStringLiteral("%1|%2").arg(monitor).arg(badge);
    auto it = m_badgeIcons.find(key);
    if (it == m_badgeIcons.end())
        it = m_badgeIcons.insert(key, badgedIcon(monitor, badge));
    return {key, *it};
}

void CloneWizardDialog::describeTarget(const QString &iid, QString *monitor, int *badge, QStringList *lines, bool *error) const
{
    *monitor = QStringLiteral("default");
    *badge = NoBadge;
    *error = false;
    if (iid == sourceIid()) {
        *badge = SourceBadge;
        lines->append(QStringLiteral("Источник: с него копируются разделы"));
        lines->append(QStringLiteral("Источник не может быть целью"));
        return;
    }
    const bool checked = targetIids().contains(iid);
    const bool inspecting = m_running && m_runAction == QLatin1String("inspect") && m_inspectRole == QLatin1String("targets")
                            && !m_inspects.contains(iid) && !m_inspectErrors.contains(iid)
                            && !m_targetPhase.value(iid).isEmpty();
    const QString analysis = m_inspects.contains(iid) ? inspectSummary(m_inspects.value(iid)) : QString();
    if (!checked) {
        lines->append(QStringLiteral("Не выбрана целью: отметьте флажок, чтобы проанализировать её и включить в план"));
        if (!analysis.isEmpty())
            lines->append(QStringLiteral("Последний анализ: %1").arg(analysis));
        else if (m_inspectErrors.contains(iid))
            lines->append(QStringLiteral("Последний анализ не удался: %1").arg(m_inspectErrors.value(iid)));
        return;
    }
    if (inspecting) {
        const QString phase = m_targetPhase.value(iid);
        const bool queued = phase == QStringLiteral("В очереди");
        *badge = queued ? QueuedBadge : BusyBadge;
        lines->append(queued ? QStringLiteral("В очереди на анализ разметки")
                             : QStringLiteral("Анализ разметки: %1").arg(phase));
        return;
    }
    if (m_inspectErrors.contains(iid)) {
        *monitor = QStringLiteral("offline");
        *badge = ErrorBadge;
        *error = true;
        lines->append(QStringLiteral("Анализ не удался: %1").arg(m_inspectErrors.value(iid)));
        lines->append(QStringLiteral("Цель пропускается: в план и перенос она не входит"));
        lines->append(QStringLiteral("Проверьте, что хост включён, вход по SSH и права root или sudo, затем нажмите "
                                     "«Анализировать заново»"));
        return;
    }
    if (analysis.isEmpty()) {
        *badge = QueuedBadge;
        lines->append(QStringLiteral("Ждёт анализа разметки"));
        return;
    }
    *monitor = QStringLiteral("online");
    lines->append(QStringLiteral("Разметка получена: %1").arg(analysis));
    // Предупреждения анализа цели (например, строки fstab без устройства).
    for (const QString &warning : m_inspects.value(iid).warnings)
        lines->append(QStringLiteral("Внимание: %1").arg(warning));
    const ClonePlanTarget *target = m_plan.target(iid);
    if (!target) {
        if (!m_planError.isEmpty()) {
            *badge = BlockedBadge;
            *error = true;
            lines->prepend(QStringLiteral("План не построен: %1").arg(m_planError));
        } else {
            *badge = BusyBadge;
            lines->prepend(QStringLiteral("Строится план раскладки разделов"));
        }
        return;
    }
    int active = 0, skipped = 0, missing = 0;
    QStringList rows;
    QStringList warnings;
    bool reboot = false;
    for (const ClonePlanRow &row : target->rows) {
        rows.append(QStringLiteral("  ") + planRowText(row));
        if (row.active())
            ++active;
        else if (row.action == QLatin1String("skip"))
            ++skipped;
        else
            ++missing;
        reboot = reboot || (row.active() && row.choice.contains(QLatin1String("_reboot")));
        if (row.active()) {
            for (const QString &warning : row.warnings) {
                if (!warnings.contains(warning))
                    warnings.append(warning);
            }
        }
    }
    const int total = int(target->rows.size());
    QString head;
    if (active == total && total > 0) {
        *badge = OkBadge;
        head = QStringLiteral("Готова к переносу: разместятся все разделы (%1)").arg(total);
    } else if (active > 0) {
        *badge = PartialBadge;
        head = QStringLiteral("Разместятся %1 из %2 разделов").arg(active).arg(total);
    } else if (missing == 0 && skipped > 0) {
        *badge = SkippedBadge;
        head = QStringLiteral("Ничего не переносится: все разделы отмечены «Не переносить»");
    } else {
        *badge = BlockedBadge;
        *error = true;
        head = QStringLiteral("Перенос невозможен%1").arg(target->reason.isEmpty() ? QString() : QStringLiteral(": ") + target->reason);
    }
    lines->prepend(head);
    lines->append(QStringLiteral("План:"));
    *lines += rows;
    if (reboot)
        lines->append(QStringLiteral("Цель будет перезагружена во время переноса"));
    for (const QString &warning : std::as_const(warnings))
        lines->append(QStringLiteral("Внимание: %1").arg(warning));
}

void CloneWizardDialog::updateTargetHost(const QString &iid, bool icons)
{
    QStandardItem *item = m_targetTree->hostItem(iid);
    if (!item)
        return;
    QString monitor;
    int badge = NoBadge;
    QStringList lines;
    bool error = false;
    describeTarget(iid, &monitor, &badge, &lines, &error);
    const bool syncing = m_planSyncing;
    m_planSyncing = true;
    item->setToolTip(lines.join(QLatin1Char('\n')));
    // Пустая кисть в ForegroundRole нарисовала бы текст чёрным: без ошибки роль очищается.
    item->setData(error ? QVariant(QBrush(ErrorColor)) : QVariant(), Qt::ForegroundRole);
    if (icons)
        m_targetTree->updateHostIcons();
    m_planSyncing = syncing;
}

void CloneWizardDialog::refreshTargets()
{
    const QString source = sourceIid();
    const bool syncing = m_planSyncing;
    m_planSyncing = true;
    QStringList hosts;
    walkItems(m_targetTree->treeModel()->invisibleRootItem(), [&](QStandardItem *item, QStandardItem *, int) {
        const QString iid = item->data(DeviceTreeView::IidRole).toString();
        if (item->column() != TargetHostColumn || iid.isEmpty())
            return;
        const bool isSource = iid == source;
        if (isSource && item->checkState() != Qt::Unchecked)
            item->setCheckState(Qt::Unchecked);
        item->setEnabled(!isSource);
        hosts.append(iid);
    });
    m_planSyncing = syncing;
    // Значок-монитор с отметкой состояния и подсказка: анализ, план, что будет с разделами.
    for (const QString &iid : std::as_const(hosts))
        updateTargetHost(iid, false);
    m_targetTree->updateHostIcons();
    updateNavigation();
}

QJsonObject CloneWizardDialog::selectionBody() const
{
    QJsonArray partitions;
    for (const QString &key : selectedPartitions()) {
        QJsonObject item{{QStringLiteral("key"), key}};
        if (m_selected.value(key))
            item.insert(QStringLiteral("swap"), true);
        partitions.append(item);
    }
    const QStringList targets = plannedTargetIids();
    QJsonObject pins;
    for (const QString &iid : targets) {
        const QHash<QString, QString> own = m_pins.value(iid);
        if (own.isEmpty())
            continue;
        QJsonObject values;
        for (auto it = own.constBegin(); it != own.constEnd(); ++it)
            values.insert(it.key(), it.value());
        pins.insert(iid, values);
    }
    if (!m_wholeDisk.isEmpty() && !saveMode()) {
        // Диск целиком: разделы задаёт диск, у каждой цели свой диск.
        QJsonObject disks;
        for (const QString &iid : targets)
            disks.insert(iid, targetDiskFor(iid));
        return {{QStringLiteral("source"), sourceIid()},
                {QStringLiteral("partitions"), QJsonArray()},
                {QStringLiteral("targets"), QJsonArray::fromStringList(targets)},
                {QStringLiteral("disk"), QJsonObject{{QStringLiteral("image"), m_wholeDisk},
                                                     {QStringLiteral("target"), m_wholeDisk},
                                                     {QStringLiteral("targets"), disks},
                                                     {QStringLiteral("align"), m_align->currentData().toString()}}},
                {QStringLiteral("allow_reboot"), false},
                {QStringLiteral("recovery_job"), recoveryJobMode()}};
    }
    return {{QStringLiteral("source"), sourceIid()},
            {QStringLiteral("partitions"), partitions},
            {QStringLiteral("targets"), QJsonArray::fromStringList(targets)},
            {QStringLiteral("pins"), pins},
            {QStringLiteral("allow_reboot"), !recoveryJobMode() && m_reboot->isChecked()},
            {QStringLiteral("recovery_job"), recoveryJobMode()}};
}

void CloneWizardDialog::setWholeDisk(const QString &path)
{
    if (path == m_wholeDisk)
        return;
    m_wholeDisk = path;
    m_selected.clear();
    m_plan = {};
    refreshSource();  // выбор разделов по диску
    applyRunMode();
    if (currentPage() == TargetsPage)
        m_planTimer->start();
}

QString CloneWizardDialog::targetDiskFor(const QString &iid) const
{
    const CloneInspect inspect = m_inspects.value(iid);
    const QString chosen = m_diskTargets.value(iid);
    const auto has = [&inspect](const QString &path) {
        return std::any_of(inspect.disks.cbegin(), inspect.disks.cend(), [&path](const CloneDisk &d) { return d.path == path; });
    };
    if (!chosen.isEmpty() && (!inspect.valid || has(chosen)))
        return chosen;
    if (has(m_wholeDisk) || inspect.disks.isEmpty())
        return m_wholeDisk;
    return inspect.disks.first().path;
}

void CloneWizardDialog::setTargetDisk(const QString &iid, const QString &path)
{
    if (iid.isEmpty() || path.isEmpty() || targetDiskFor(iid) == path)
        return;
    m_diskTargets.insert(iid, path);
    m_planTimer->start();
}

bool CloneWizardDialog::recoveryJobMode() const
{
    // Сохранение образа идёт с хоста-источника, целей нет.
    return m_runMode && !saveMode() && m_runMode->currentData().toString() == QLatin1String("recovery_job");
}

void CloneWizardDialog::applyRunMode()
{
    const bool recovery = recoveryJobMode();
    // Диск целиком размечается одной командой: сжатия и замены с перезагрузкой у него нет.
    m_reboot->setVisible(!recovery && m_wholeDisk.isEmpty());
    m_diskRow->setVisible(!m_wholeDisk.isEmpty() && !saveMode());
    m_runModeHint->setVisible(recovery);
    // В Recovery поток идёт только через ядро, своего экрана хода у цели нет (на экране - консоль Recovery).
    m_direct->setEnabled(!recovery);
    m_screen->setEnabled(!recovery);
    const QString why = recovery ? QStringLiteral("При переносе заданием DNO Recovery поток идёт через ядро, "
                                                  "ход показывает консоль Recovery на экране цели")
                                 : QString();
    m_direct->setToolTip(why);
    m_screen->setToolTip(why);
    if (recovery)
        m_relay->setChecked(true);
}

QJsonObject CloneWizardDialog::optionsBody() const
{
    const bool recovery = recoveryJobMode();
    return {{QStringLiteral("transport"), !recovery && m_direct->isChecked() ? QStringLiteral("direct") : QStringLiteral("relay")},
            {QStringLiteral("parallel"), m_parallel->value()},
            {QStringLiteral("screen"), !recovery && m_screen->isChecked()},
            {QStringLiteral("compression"), m_compress->isChecked() ? QStringLiteral("auto") : QStringLiteral("off")},
            {QStringLiteral("confirm"), m_confirm->isChecked()},
            {QStringLiteral("plan_hash"), m_plan.hash}};
}

void CloneWizardDialog::requestPlan()
{
    m_planTimer->stop();
    const QStringList targets = targetIids();
    QString missing;
    if (sourceIid().isEmpty() || m_selected.isEmpty())
        missing = QStringLiteral("Выберите источник и разделы");
    else if (targets.isEmpty())
        missing = QStringLiteral("Отметьте цели");
    // Анализируются только цели без анализа: уже проанализированные повторно не опрашиваются.
    // Цели с ошибкой анализа сами не повторяются (иначе недоступный хост опрашивался бы по кругу).
    QStringList fresh;
    int failed = 0;
    for (const QString &iid : targets) {
        if (m_inspectErrors.contains(iid))
            ++failed;
        else if (!m_inspects.contains(iid))
            fresh.append(iid);
    }
    if (missing.isEmpty() && !fresh.isEmpty()) {
        if (!m_running && m_stack->currentIndex() == TargetsPage && startInspect(fresh, QStringLiteral("targets")))
            return;
        // Идёт другой запуск: анализ начнётся после него (onFinished снова строит план).
        missing = QStringLiteral("Цели ждут анализа разметки");
    }
    if (missing.isEmpty() && failed == targets.size())
        missing = QStringLiteral("Анализ отмеченных целей не удался: проверьте хосты и нажмите «Анализировать заново»");
    if (!missing.isEmpty()) {
        ++m_planSeq;
        m_plan = {};
        m_planError = missing;
        refreshTargets();
        refreshPlanView();
        return;
    }
    const int seq = ++m_planSeq;
    m_status->setText(QStringLiteral("Расчёт плана…"));
    m_connection->request("POST", QStringLiteral("/clone/plan"), selectionBody(), {}, this,
                          [this, seq](const ApiResult &result) {
                              if (seq != m_planSeq)
                                  return;
                              if (!result.ok && result.code == QLatin1String("stale") && !m_running) {
                                  // Ядро забыло анализ части хостов (срок хранения): заново только их.
                                  // Повтор - только если хост был проанализирован у окна, иначе по кругу.
                                  bool source = false;
                                  bool dropped = false;
                                  for (const QJsonValue &value : result.extra.value(QStringLiteral("hosts")).toArray()) {
                                      const QString iid = value.toString();
                                      if (iid == sourceIid())
                                          source = m_inspects.remove(iid) > 0;
                                      else
                                          dropped = m_inspects.remove(iid) > 0 || dropped;
                                  }
                                  // После анализа источника onFinished снова строит план, а он доанализирует цели.
                                  if (source && startInspect({sourceIid()}, QStringLiteral("source")))
                                      return;
                                  if (dropped) {
                                      requestPlan();
                                      return;
                                  }
                              }
                              if (!result.ok) {
                                  m_plan = {};
                                  m_planError = result.message;
                                  m_status->setText(QStringLiteral("План не построен: %1").arg(result.message));
                                  refreshTargets();
                                  refreshPlanView();
                                  return;
                              }
                              m_planError.clear();
                              applyPlan(result.object());
                          });
}

void CloneWizardDialog::applyPlan(const QJsonObject &plan)
{
    ++m_planSeq;
    m_planTimer->stop();
    m_plan = parseClonePlan(plan);
    m_planError.clear();
    if (!m_plan.target(m_planIid) && !m_plan.targets.isEmpty())
        m_planIid = m_plan.targets.first().iid;
    int ready = 0;
    for (const ClonePlanTarget &target : std::as_const(m_plan.targets))
        ready += target.okRows > 0 ? 1 : 0;
    QString text = QStringLiteral("План готов: целей с переносом %1 из %2").arg(ready).arg(m_plan.targets.size());
    if (const qsizetype failed = targetIids().size() - plannedTargetIids().size(); failed > 0)
        text += QStringLiteral("; пропущено без анализа: %1").arg(failed);
    m_status->setText(text);
    refreshTargets();
    refreshPlanView();
    refreshSummary();
}

QList<CloneChoice> CloneWizardDialog::choicesFor(const QString &iid, const QString &key) const
{
    if (const ClonePlanTarget *target = m_plan.target(iid)) {
        for (const ClonePlanRow &row : target->rows) {
            if (row.key == key)
                return row.choices;
        }
    }
    return {};
}

void CloneWizardDialog::setPin(const QString &iid, const QString &key, const QString &value)
{
    if (iid.isEmpty() || key.isEmpty())
        return;
    if (value.isEmpty() && !key.startsWith(QLatin1String("mount:")))
        m_pins[iid].remove(key);
    else
        m_pins[iid].insert(key, value);
    requestPlan();
}

int CloneWizardDialog::applyChoiceToAll(const QString &iid, const QString &key)
{
    const ClonePlanTarget *own = m_plan.target(iid);
    if (!own)
        return 0;
    QString value;
    for (const ClonePlanRow &row : own->rows) {
        if (row.key == key)
            value = m_pins.value(iid).value(key, row.choice);
    }
    if (value.isEmpty())
        return 0;
    const QString prefix = value.section(QLatin1Char(':'), 0, 0);
    const QString mountKey = QStringLiteral("mount:") + key;
    int count = 0;
    for (const ClonePlanTarget &target : std::as_const(m_plan.targets)) {
        if (target.iid == iid)
            continue;
        for (const ClonePlanRow &row : target.rows) {
            if (row.key != key)
                continue;
            QString chosen;
            for (const CloneChoice &choice : row.choices) {
                if (choice.enabled && choice.value == value)
                    chosen = choice.value;
            }
            for (const CloneChoice &choice : row.choices) {
                if (chosen.isEmpty() && choice.enabled && choice.value.section(QLatin1Char(':'), 0, 0) == prefix)
                    chosen = choice.value;
            }
            if (chosen.isEmpty())
                continue;
            m_pins[target.iid].insert(key, chosen);
            if (m_pins.value(iid).contains(mountKey))
                m_pins[target.iid].insert(mountKey, m_pins.value(iid).value(mountKey));
            ++count;
        }
    }
    if (count)
        requestPlan();
    return count;
}

void CloneWizardDialog::showPlanMenu(const QPoint &pos)
{
    const QModelIndex index = m_planView->indexAt(pos);
    if (!index.isValid() || m_running)
        return;
    const QString key = index.siblingAtColumn(0).data(KeyRole).toString();
    QMenu menu(this);
    QAction *all = menu.addAction(QStringLiteral("Применить такой выбор ко всем целям"));
    QAction *reset = menu.addAction(QStringLiteral("Вернуть автоматический план этой цели"));
    reset->setEnabled(!m_pins.value(m_planIid).isEmpty());
    QAction *chosen = menu.exec(m_planView->viewport()->mapToGlobal(pos));
    if (chosen == all) {
        const int count = applyChoiceToAll(m_planIid, key);
        m_status->setText(QStringLiteral("Выбор применён к целям: %1").arg(count));
    } else if (chosen == reset) {
        m_pins.remove(m_planIid);
        requestPlan();
    }
}

void CloneWizardDialog::showPlanFor(const QString &iid)
{
    if (iid == sourceIid())
        return;
    m_planIid = iid;
    refreshPlanView();
}

void CloneWizardDialog::refreshPlanView()
{
    m_planSyncing = true;
    m_planModel->removeRows(0, m_planModel->rowCount());
    const ClonePlanTarget *target = m_plan.target(m_planIid);
    const bool inspected = m_inspects.contains(m_planIid);
    if (m_planIid.isEmpty()) {
        m_planTitle->setText(QStringLiteral("Выберите цель в дереве"));
    } else {
        QString title = QStringLiteral("План для %1").arg(hostName(m_planIid));
        if (m_inspectErrors.contains(m_planIid))
            title += QStringLiteral(": ошибка анализа: %1").arg(m_inspectErrors.value(m_planIid));
        else if (target && !target->reason.isEmpty())
            title += QStringLiteral(": %1").arg(target->reason);
        else if (inspected)
            title += QStringLiteral(" (%1)").arg(inspectSummary(m_inspects.value(m_planIid)));
        m_planTitle->setText(title);
    }
    // Диск целиком: диски показанной цели и её выбор.
    m_diskSyncing = true;
    m_targetDisk->clear();
    if (!m_wholeDisk.isEmpty() && inspected) {
        for (const CloneDisk &disk : m_inspects.value(m_planIid).disks) {
            QString text = QStringLiteral("%1 (%2)").arg(disk.path, cloneSizeText(disk.size));
            if (!disk.model.isEmpty())
                text += QStringLiteral(" ") + disk.model;
            m_targetDisk->addItem(text, disk.path);
        }
        m_targetDisk->setCurrentIndex(std::max(0, m_targetDisk->findData(targetDiskFor(m_planIid))));
    }
    m_targetDisk->setEnabled(!m_running && m_targetDisk->count() > 0);
    m_align->setEnabled(!m_running);
    m_diskSyncing = false;
    if (target && !target->diskWarnings.isEmpty())
        m_planTitle->setToolTip(target->diskWarnings.join(QLatin1Char('\n')));
    else
        m_planTitle->setToolTip(QString());
    if (!target) {
        m_currentBar->setDisks(inspected ? cloneCurrentBars(m_inspects.value(m_planIid), nullptr) : QList<PartitionDisk>());
        m_currentBar->setPlaceholder(inspected ? QString() : QStringLiteral("Цель ещё не проанализирована"));
        m_planBar->setDisks({});
        m_planBar->setPlaceholder(!m_planError.isEmpty() ? m_planError
                                  : inspected ? QStringLiteral("Отметьте цель, чтобы построить план")
                                              : QStringLiteral("План появится после анализа цели"));
        m_planSyncing = false;
        updateNavigation();
        return;
    }
    refreshPlanBars(QString());
    for (const ClonePlanRow &row : target->rows) {
        QList<QStandardItem *> cells;
        for (int column = 0; column < PlanColumnCount; ++column) {
            auto *cell = new QStandardItem;
            cell->setEditable(false);
            cell->setData(row.key, KeyRole);
            cells.append(cell);
        }
        QStringList details;
        if (row.swap)
            details.append(QStringLiteral("swap"));
        else if (!row.fstype.isEmpty())
            details.append(row.fstype);
        if (!row.label.isEmpty())
            details.append(row.label);
        cells[PlanSourceColumn]->setText(details.isEmpty() ? row.key : QStringLiteral("%1 (%2)").arg(row.key, details.join(QStringLiteral(", "))));
        cells[PlanNeedColumn]->setText(cloneSizeText(row.minSize));
        QString actionText = cloneActionText(row);
        for (const CloneChoice &choice : row.choices) {
            if (choice.value == row.choice && !choice.text.isEmpty())
                actionText = choice.text;
        }
        cells[PlanActionColumn]->setText(actionText);
        cells[PlanActionColumn]->setData(row.choice, ChoiceRole);
        cells[PlanActionColumn]->setEditable(!m_running && row.choices.size() > 1);
        if (row.action == QLatin1String("replace"))
            cells[PlanActionColumn]->setForeground(ErrorColor);
        if (row.action == QLatin1String("replace") || row.action == QLatin1String("merge"))
            cells[PlanDeviceColumn]->setText(row.device);
        else if (row.active())
            cells[PlanDeviceColumn]->setText(row.newTable ? QStringLiteral("%1 (новая таблица GPT)").arg(row.disk) : row.disk);
        const bool merge = row.action == QLatin1String("merge");
        const bool replace = row.action == QLatin1String("replace") || merge;
        cells[PlanSizeColumn]->setText(row.active() && !merge ? cloneSizeText(row.size) : QString());
        cells[PlanMountColumn]->setText(merge ? row.targetMount : replace && row.mount.isEmpty() ? row.targetMount : row.mount);
        cells[PlanMountColumn]->setEditable(!m_running && row.active() && !row.swap && !row.image && !replace);
        cells[PlanMountColumn]->setToolTip(row.image ? QStringLiteral("Копия образом в fstab цели не добавляется")
                                           : merge   ? QStringLiteral("Раздел цели остаётся, где был: fstab не меняется")
                                           : replace ? QStringLiteral("Заменённый раздел подключается туда же, куда прежний")
                                                     : QStringLiteral("Куда подключить раздел на цели (fstab). Пусто - не подключать"));
        QStringList notes;
        if (row.action == QLatin1String("shrink"))
            notes.append(QStringLiteral("%1 уменьшится до %2").arg(row.shrink, cloneSizeText(row.shrinkTo)));
        if (row.image)
            notes.append(QStringLiteral("копия образом"));
        if (!row.reason.isEmpty())
            notes.append(row.reason);
        notes += row.warnings;
        cells[PlanNoteColumn]->setText(notes.join(QStringLiteral("; ")));
        cells[PlanNoteColumn]->setToolTip(notes.join(QLatin1Char('\n')));
        if (row.action == QLatin1String("none"))
            cells[PlanNoteColumn]->setForeground(ErrorColor);
        m_planModel->appendRow(cells);
    }
    m_planSyncing = false;
    updateNavigation();
}

void CloneWizardDialog::refreshPlanBars(const QString &currentKey)
{
    const ClonePlanTarget *target = m_plan.target(m_planIid);
    const CloneInspect inspect = m_inspects.value(m_planIid);
    m_currentBar->setDisks(cloneCurrentBars(inspect, target, currentKey));
    m_planBar->setDisks(clonePlanBars(inspect, target, currentKey));
}

// --- Параметры -------------------------------------------------------------------------------------

void CloneWizardDialog::refreshSummary()
{
    if (saveMode()) {
        QString html = QStringLiteral("<p><b>Образ хоста %1</b> в файл %2</p><ul>")
                           .arg(hostName(sourceIid()).toHtmlEscaped(), saveFilePath().toHtmlEscaped());
        qint64 total = 0;
        const CloneInspect inspect = m_inspects.value(sourceIid());
        for (const QString &key : selectedPartitions()) {
            const ClonePartition *part = inspect.partition(key);
            if (!part)
                continue;
            if (m_selected.value(key)) {
                html += QStringLiteral("<li>%1: swap (в образе только размер)</li>").arg(key.toHtmlEscaped());
                continue;
            }
            const qint64 used = part->method == QLatin1String("image") ? part->size : part->used;
            total += std::max<qint64>(0, used);
            html += QStringLiteral("<li>%1 (%2): %3, %4</li>")
                        .arg(key.toHtmlEscaped(), part->fstype.toHtmlEscaped(), cloneSizeText(used),
                             cloneMethodText(part->method).toHtmlEscaped());
        }
        html += QStringLiteral("</ul><p>Данных: %1 (файлы образа меньше при сжатии). Разделы источника не меняются: "
                               "btrfs на записи читается со временного снимка.</p>")
                    .arg(cloneSizeText(total));
        m_summary->setHtml(html);
        return;
    }
    QString html = QStringLiteral("<p><b>Источник:</b> %1; разделов: %2; целей: %3</p>")
                       .arg(hostName(sourceIid()).toHtmlEscaped())
                       .arg(m_selected.size())
                       .arg(m_plan.targets.size());
    if (recoveryJobMode())
        html += QStringLiteral("<p><b>Заданием DNO Recovery:</b> каждая цель перезагрузится в DNO Recovery (нет на "
                               "цели или устарел - сначала поставится), перенос пойдёт там через ядро, затем цель "
                               "вернётся в систему. При ошибке Recovery останется на цели и будет ждать оператора. "
                               "Окно должно оставаться открытым до конца переноса.</p>");
    QStringList skipped;
    for (const QString &iid : targetIids()) {
        if (m_inspectErrors.contains(iid))
            skipped.append(hostName(iid));
    }
    if (!skipped.isEmpty())
        html += QStringLiteral("<p><span style='color:#d93025'>Пропускаются (анализ не удался): %1</span></p>")
                    .arg(skipped.join(QStringLiteral(", ")).toHtmlEscaped());
    int destroyed = 0;
    for (const ClonePlanTarget &target : std::as_const(m_plan.targets)) {
        html += QStringLiteral("<p><b>%1</b>").arg(hostName(target.iid).toHtmlEscaped());
        if (!target.reason.isEmpty())
            html += QStringLiteral(" <span style='color:#d93025'>%1</span>").arg(target.reason.toHtmlEscaped());
        if (target.diskRecovery && !recoveryJobMode())
            html += QStringLiteral(" (диск занят системой: выберите «Выполнить: заданием DNO Recovery»)");
        html += QStringLiteral("</p>");
        if (!target.wholeDisk.isEmpty()) {
            html += QStringLiteral("<p><span style='color:#d93025'>Диск %1 размечается заново (%2 целиком)%3</span></p>")
                        .arg(target.wholeDisk.toHtmlEscaped(), m_wholeDisk.toHtmlEscaped(),
                             target.diskRemove.isEmpty() ? QString()
                             : QStringLiteral(": удаляются %1").arg(target.diskRemove.join(QStringLiteral(", ")).toHtmlEscaped()));
            destroyed += int(target.diskRemove.size());
            for (const QString &warning : target.diskWarnings)
                html += QStringLiteral("<p style='color:gray'>%1</p>").arg(warning.toHtmlEscaped());
        }
        html += QStringLiteral("<ul>");
        for (const ClonePlanRow &row : target.rows) {
            QString line = row.key.toHtmlEscaped() + QStringLiteral(": ");
            if (row.action == QLatin1String("replace")) {
                ++destroyed;
                line += QStringLiteral("<span style='color:#d93025'>%1 будет уничтожен и заменён</span>").arg(row.device.toHtmlEscaped());
            } else if (row.action == QLatin1String("merge")) {
                line += QStringLiteral("файлы скопируются в %1 (раздел не очищается, совпадающие файлы заменятся)")
                            .arg(row.device.toHtmlEscaped());
            } else if (row.action == QLatin1String("free")) {
                line += QStringLiteral("новый раздел %1 на %2").arg(cloneSizeText(row.size), row.disk.toHtmlEscaped());
            } else if (row.action == QLatin1String("shrink")) {
                line += QStringLiteral("новый раздел %1; %2 уменьшится до %3")
                            .arg(cloneSizeText(row.size), row.shrink.toHtmlEscaped(), cloneSizeText(row.shrinkTo));
                if (!row.shrinkUnmount.isEmpty())
                    line += QStringLiteral(" <span style='color:#d93025'>(отключится от %1, программы на нём завершатся)</span>")
                                .arg(row.shrinkUnmount.join(QStringLiteral(", ")).toHtmlEscaped());
            } else {
                line += QStringLiteral("<span style='color:gray'>%1</span>")
                            .arg((row.reason.isEmpty() ? cloneActionText(row) : row.reason).toHtmlEscaped());
            }
            if (row.image && row.active())
                line += QStringLiteral(", образом");
            if (!row.mount.isEmpty() && row.active() && row.action != QLatin1String("merge"))
                line += QStringLiteral(", подключение %1").arg(row.mount.toHtmlEscaped());
            html += QStringLiteral("<li>%1</li>").arg(line);
        }
        html += QStringLiteral("</ul>");
    }
    if (destroyed)
        html += QStringLiteral("<p style='color:#d93025'><b>Будет уничтожено разделов: %1</b></p>").arg(destroyed);
    m_summary->setHtml(html);
}

void CloneWizardDialog::cloneClicked()
{
    const int targets = int(m_plan.targets.size());
    const auto answer = QMessageBox::warning(
        this, QStringLiteral("Клонирование разделов"),
        (recoveryJobMode()
             ? QStringLiteral("Перенести разделы на целей: %1? Цели перезагрузятся в DNO Recovery, перенос пойдёт там. "
                              "Данные заменяемых разделов будут уничтожены.")
             : QStringLiteral("Перенести разделы на целей: %1? Данные заменяемых разделов будут уничтожены.")).arg(targets),
        QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
    if (answer != QMessageBox::Yes)
        return;
    if (startRun(QStringLiteral("clone")))
        setPage(RunPage);
}

// --- Запуски ---------------------------------------------------------------------------------------

void CloneWizardDialog::setRunning(bool running)
{
    m_running = running;
    const bool transfer = running && m_runAction != QLatin1String("inspect");
    m_animator->setActive(transfer);
    m_runProgress->setFlowing(transfer);
    m_abort->setEnabled(transfer);
    // Во время проверки и переноса окно закрывается только через «Прервать».
    m_closeAllowed = !transfer;
    m_close->setVisible(!m_embedded && m_closeAllowed);
    updateNavigation();
}

bool CloneWizardDialog::startInspect(const QStringList &iids, const QString &role)
{
    if (m_running || iids.isEmpty())
        return false;
    QJsonArray items;
    for (const QString &iid : iids) {
        items.append(QJsonObject{{QStringLiteral("iid"), iid}});
        m_inspectErrors.remove(iid);
        if (role == QLatin1String("targets")) {
            m_inspects.remove(iid);
            setTargetStatus(iid, InspectStatus, QStringLiteral("В очереди"));
        }
    }
    if (role == QLatin1String("source"))
        m_inspects.remove(iids.first());
    m_runId = QUuid::createUuid().toString(QUuid::Id128);
    m_runAction = QStringLiteral("inspect");
    m_inspectRole = role;
    m_plan = {};
    setRunning(true);
    if (role == QLatin1String("source"))
        refreshSource();
    m_status->setText(QStringLiteral("Анализ разметки…"));
    const QString runId = m_runId;
    m_connection->request("POST", QStringLiteral("/clone/runs"),
                          QJsonObject{{QStringLiteral("run_id"), runId},
                                      {QStringLiteral("action"), QStringLiteral("inspect")},
                                      {QStringLiteral("items"), items}},
                          {}, this, [this, runId, iids, role](const ApiResult &result) {
                              if (result.ok || runId != m_runId)
                                  return;
                              for (const QString &iid : iids)
                                  m_inspectErrors.insert(iid, result.message);
                              m_status->setText(QStringLiteral("Анализ не запущен: %1").arg(result.message));
                              m_runId.clear();
                              setRunning(false);
                              if (role == QLatin1String("source"))
                                  refreshSource();
                              else
                                  refreshTargets();
                          });
    return true;
}

bool CloneWizardDialog::startRun(const QString &action)
{
    if (m_running || m_plan.hash.isEmpty() || plannedTargetIids().isEmpty())
        return false;
    QJsonObject body = selectionBody();
    body.insert(QStringLiteral("run_id"), QUuid::createUuid().toString(QUuid::Id128));
    body.insert(QStringLiteral("action"), action);
    body.insert(QStringLiteral("options"), optionsBody());
    m_runId = body.value(QStringLiteral("run_id")).toString();
    m_runAction = action;
    m_finished = false;
    m_runStates.clear();
    buildRunTree();
    m_runProgress->setValue(0);
    const QString title = action == QLatin1String("clone") ? QStringLiteral("Клонирование") : QStringLiteral("Проверка без изменений");
    QString head = QStringLiteral("--- %1: целей %2").arg(title).arg(plannedTargetIids().size());
    if (const qsizetype failed = targetIids().size() - plannedTargetIids().size(); failed > 0)
        head += QStringLiteral(", пропущено без анализа: %1").arg(failed);
    m_log->appendPlainText(head);
    m_runStatus->setText(title + QStringLiteral("…"));
    m_status->setText(title + QStringLiteral("…"));
    setRunning(true);
    const QString runId = m_runId;
    m_connection->request("POST", QStringLiteral("/clone/runs"), body, {}, this, [this, runId](const ApiResult &result) {
        if (result.ok || runId != m_runId)
            return;
        m_log->appendPlainText(QStringLiteral("Ошибка запуска: %1").arg(result.message));
        m_runStatus->setText(QStringLiteral("Ошибка запуска: %1").arg(result.message));
        m_status->setText(m_runStatus->text());
        m_runId.clear();
        if (result.code == QLatin1String("stale"))
            m_plan = {};
        setRunning(false);
    });
    return true;
}

bool CloneWizardDialog::startSave()
{
    if (m_running || !saveMode() || sourceIid().isEmpty() || !m_saveFileOk)
        return false;
    const QString path = saveFilePath();
    QJsonObject body{{QStringLiteral("run_id"), QUuid::createUuid().toString(QUuid::Id128)},
                     {QStringLiteral("action"), QStringLiteral("save_image")},
                     {QStringLiteral("source"), sourceIid()},
                     {QStringLiteral("partitions"), m_wholeDisk.isEmpty() ? selectionBody().value(QStringLiteral("partitions"))
                                                                          : QJsonValue(QJsonArray())},
                     {QStringLiteral("image"), QJsonObject{{QStringLiteral("path"), path}}},
                     {QStringLiteral("options"), QJsonObject{{QStringLiteral("compression"),
                                                              m_compress->isChecked() ? QStringLiteral("auto") : QStringLiteral("off")}}}};
    if (!m_wholeDisk.isEmpty())
        body.insert(QStringLiteral("disk"), QJsonArray{m_wholeDisk});  // описание образа хранит все разделы диска
    m_settings->setValue(QStringLiteral("save_parent"), QFileInfo(path).absolutePath());
    m_runId = body.value(QStringLiteral("run_id")).toString();
    m_runAction = QStringLiteral("save_image");
    m_finished = false;
    m_runStates.clear();
    buildRunTree();
    m_runProgress->setValue(0);
    m_log->appendPlainText(QStringLiteral("--- Сохранение образа: %1").arg(path));
    m_runStatus->setText(QStringLiteral("Сохранение образа…"));
    m_status->setText(m_runStatus->text());
    m_saveFileOk = false;  // после сохранения файл проверяется заново
    setRunning(true);
    const QString runId = m_runId;
    m_connection->request("POST", QStringLiteral("/clone/runs"), body, {}, this, [this, runId](const ApiResult &result) {
        if (result.ok || runId != m_runId)
            return;
        m_log->appendPlainText(QStringLiteral("Ошибка запуска: %1").arg(result.message));
        m_runStatus->setText(QStringLiteral("Ошибка запуска: %1").arg(result.message));
        m_status->setText(m_runStatus->text());
        m_runId.clear();
        setRunning(false);
        checkSaveFile();
    });
    return true;
}

void CloneWizardDialog::abortRun()
{
    if (!m_running || m_runId.isEmpty())
        return;
    m_abort->setEnabled(false);
    m_runStatus->setText(QStringLiteral("Прерывание…"));
    m_connection->request("POST", QStringLiteral("/clone/runs/%1/cancel").arg(m_runId), QJsonValue(), {}, m_connection,
                          [](const ApiResult &) {});
}

void CloneWizardDialog::buildRunTree()
{
    m_runTree->clear();
    m_runItems.clear();
    m_runParts.clear();
    if (m_runAction == QLatin1String("save_image")) {
        auto *source = new QTreeWidgetItem(m_runTree);
        source->setText(RunHostColumn, QStringLiteral("%1 (источник образа)").arg(hostName(sourceIid())));
        m_runItems.insert(sourceIid(), source);
        for (const QString &key : selectedPartitions()) {
            if (m_selected.value(key))
                continue;
            auto *part = new QTreeWidgetItem(source);
            part->setText(RunHostColumn, key);
            part->setText(RunPhaseColumn, QStringLiteral("В очереди"));
            m_runParts[sourceIid()].insert(key, part);
        }
        source->setExpanded(true);
        return;
    }
    if (m_runAction == QLatin1String("clone")) {
        auto *source = new QTreeWidgetItem(m_runTree);
        source->setText(RunHostColumn, QStringLiteral("%1 (источник)").arg(hostName(sourceIid())));
        m_runItems.insert(sourceIid(), source);
    }
    for (const ClonePlanTarget &target : std::as_const(m_plan.targets)) {
        auto *item = new QTreeWidgetItem(m_runTree);
        item->setText(RunHostColumn, hostName(target.iid));
        m_runItems.insert(target.iid, item);
        for (const ClonePlanRow &row : target.rows) {
            if (!row.active())
                continue;
            auto *part = new QTreeWidgetItem(item);
            const bool onPartition = row.action == QLatin1String("replace") || row.action == QLatin1String("merge");
            part->setText(RunHostColumn, QStringLiteral("%1 -> %2%3").arg(row.key, onPartition ? row.device : row.disk,
                                                                          row.action == QLatin1String("merge")
                                                                              ? QStringLiteral(" (файлы)") : QString()));
            part->setText(RunPhaseColumn, QStringLiteral("В очереди"));
            m_runParts[target.iid].insert(row.key, part);
        }
        item->setExpanded(true);
    }
}

void CloneWizardDialog::handleEvent(const QString &type, const QJsonObject &data)
{
    if (m_runId.isEmpty() || str(data, "client_id") != m_connection->clientId() || str(data, "run_id") != m_runId)
        return;
    if (type == QLatin1String("clone.hosts")) {
        for (const QJsonValue &value : data.value(QStringLiteral("items")).toArray())
            applyHostEvent(value.toObject());
        if (m_runAction != QLatin1String("inspect"))
            updateRunTotals();
    } else if (type == QLatin1String("clone.log")) {
        for (const QJsonValue &value : data.value(QStringLiteral("entries")).toArray()) {
            const QJsonObject entry = value.toObject();
            m_log->appendPlainText(QStringLiteral("[%1] %2").arg(str(entry, "host"), str(entry, "message")));
        }
    } else if (type == QLatin1String("clone.finished")) {
        onFinished(data);
    }
}

void CloneWizardDialog::applyInspect(const QString &iid, const QJsonObject &inspect)
{
    // Данные пришли не от запуска окна (тесты, снимки): анализ окна больше не ждём.
    if (m_running && m_runAction == QLatin1String("inspect")) {
        m_runId.clear();
        setRunning(false);
    }
    m_inspects.insert(iid, parseCloneInspect(inspect));
    m_inspectErrors.remove(iid);
    if (iid == sourceIid()) {
        m_sourceTimer->stop();
        if (m_shownSource != iid) {
            m_shownSource = iid;
            m_selected.clear();
            m_wholeDisk.clear();
        }
        refreshSource();
    }
    refreshTargets();
    if (iid == m_planIid)
        refreshPlanView();
}

void CloneWizardDialog::applyHostEvent(const QJsonObject &item)
{
    const QString iid = str(item, "iid");
    if (iid.isEmpty())
        return;
    if (m_runAction != QLatin1String("inspect")) {
        applyRunItem(item);
        return;
    }
    const QString state = str(item, "state");
    if (item.value(QStringLiteral("inspect")).isObject()) {
        m_inspects.insert(iid, parseCloneInspect(item.value(QStringLiteral("inspect")).toObject()));
        m_inspectErrors.remove(iid);
    }
    if (state == QLatin1String("failed") || state == QLatin1String("cancelled"))
        m_inspectErrors.insert(iid, str(item, "error").isEmpty() ? cloneStateText(state) : str(item, "error"));
    if (m_inspectRole == QLatin1String("source")) {
        if (iid == m_shownSource) {
            if (Terminal.contains(state) || m_inspects.contains(iid))
                refreshSource();
            else if (item.contains(QStringLiteral("phase")))
                m_sourceBar->setPlaceholder(QStringLiteral("Анализ разметки: %1").arg(str(item, "phase")));
        }
        return;
    }
    if (m_inspectErrors.contains(iid))
        setTargetStatus(iid, InspectStatus, QStringLiteral("Ошибка"), m_inspectErrors.value(iid), true);
    else if (m_inspects.contains(iid))
        setTargetStatus(iid, InspectStatus, inspectSummary(m_inspects.value(iid)));
    else if (item.contains(QStringLiteral("phase")))
        setTargetStatus(iid, InspectStatus, str(item, "phase"));
    if (iid == m_planIid)
        refreshPlanView();
}

void CloneWizardDialog::applyRunItem(const QJsonObject &item)
{
    const QString iid = str(item, "iid");
    QJsonObject &state = m_runStates[iid];
    for (auto it = item.constBegin(); it != item.constEnd(); ++it)
        state.insert(it.key(), it.value());
    QTreeWidgetItem *row = m_runItems.value(iid);
    if (!row)
        return;
    const QString hostState = str(state, "state");
    const QJsonValue percent = state.value(QStringLiteral("percent"));
    const auto setProgress = [](QTreeWidgetItem *target, const QString &status, const QJsonValue &value) {
        if (value.isDouble())
            target->setData(RunProgressColumn, ProgressRole, QPoint(int(value.toDouble() * 10), 1000));
        else if (status == QLatin1String("done"))
            target->setData(RunProgressColumn, ProgressRole, QPoint(1000, 1000));
        else if (Flowing.contains(status))
            target->setData(RunProgressColumn, ProgressRole, QPoint(0, 0));
        else
            target->setData(RunProgressColumn, ProgressRole, QVariant());
        target->setData(RunProgressColumn, FlowRole, Flowing.contains(status));
        target->setText(RunProgressColumn, value.isDouble() ? QStringLiteral("%1%").arg(value.toDouble(), 0, 'f', 1) : QString());
    };
    setProgress(row, hostState, percent);
    row->setText(RunPhaseColumn, str(state, "phase").isEmpty() ? cloneStateText(hostState) : str(state, "phase"));
    const double total = state.value(QStringLiteral("bytes_total")).toDouble();
    const double done = state.value(QStringLiteral("bytes_done")).toDouble();
    const double rate = state.value(QStringLiteral("rate")).toDouble();
    row->setText(RunBytesColumn, total > 0 ? QStringLiteral("%1 из %2").arg(cloneSizeText(qint64(done)), cloneSizeText(qint64(total))) : QString());
    const bool active = Flowing.contains(hostState);
    row->setText(RunRateColumn, active && rate > 0 ? QStringLiteral("%1/с").arg(cloneSizeText(qint64(rate))) : QString());
    row->setText(RunEtaColumn, active && rate > 0 && total > done ? durationText((total - done) / rate) : QString());
    const QString error = str(state, "error");
    QString result;
    if (Terminal.contains(hostState))
        result = error.isEmpty() ? cloneStateText(hostState) : QStringLiteral("%1: %2").arg(cloneStateText(hostState), error);
    else if (!error.isEmpty())
        result = error;
    row->setText(RunResultColumn, result);
    QStringList tips;
    if (!error.isEmpty())
        tips.append(error);
    for (const QJsonValue &warning : state.value(QStringLiteral("warnings")).toArray())
        tips.append(warning.toString());
    row->setToolTip(RunResultColumn, tips.join(QLatin1Char('\n')));
    row->setForeground(RunResultColumn, hostState == QLatin1String("failed") || !error.isEmpty() ? QBrush(ErrorColor) : QBrush());
    if (item.value(QStringLiteral("partitions")).isArray()) {
        for (const QJsonValue &value : item.value(QStringLiteral("partitions")).toArray()) {
            const QJsonObject part = value.toObject();
            QTreeWidgetItem *child = m_runParts.value(iid).value(str(part, "key"));
            if (!child)
                continue;
            const QString partState = str(part, "state");
            setProgress(child, partState, part.value(QStringLiteral("percent")));
            child->setText(RunPhaseColumn, cloneStateText(partState));
            child->setText(RunResultColumn, Terminal.contains(partState) ? cloneStateText(partState) : QString());
            child->setForeground(RunResultColumn, partState == QLatin1String("failed") ? QBrush(ErrorColor) : QBrush());
        }
    }
}

void CloneWizardDialog::updateRunTotals()
{
    if (m_runAction == QLatin1String("save_image")) {
        const QJsonObject state = m_runStates.value(sourceIid());
        const QString status = str(state, "state");
        m_runProgress->setValue(Terminal.contains(status) ? 1000 : int(state.value(QStringLiteral("percent")).toDouble() * 10));
        if (m_running)
            m_runStatus->setText(str(state, "phase").isEmpty() ? QStringLiteral("Сохранение образа…") : str(state, "phase"));
        return;
    }
    double sum = 0;
    int count = 0;
    int done = 0;
    int failed = 0;
    for (const ClonePlanTarget &target : std::as_const(m_plan.targets)) {
        const QJsonObject state = m_runStates.value(target.iid);
        const QString status = str(state, "state");
        ++count;
        if (Terminal.contains(status)) {
            sum += 100;
            done += status == QLatin1String("done") ? 1 : 0;
            failed += status == QLatin1String("done") ? 0 : 1;
        } else {
            sum += state.value(QStringLiteral("percent")).toDouble();
        }
    }
    if (count)
        m_runProgress->setValue(int(sum * 10 / count));
    if (m_running)
        m_runStatus->setText(QStringLiteral("Готово целей: %1 из %2, с ошибкой: %3").arg(done).arg(count).arg(failed));
}

void CloneWizardDialog::onFinished(const QJsonObject &data)
{
    const bool inspect = m_runAction == QLatin1String("inspect");
    const int ok = data.value(QStringLiteral("ok")).toInt();
    const int failed = data.value(QStringLiteral("failed")).toInt();
    const bool aborted = data.value(QStringLiteral("aborted")).toBool();
    m_runId.clear();
    setRunning(false);
    if (inspect) {
        m_status->setText(QStringLiteral("Анализ завершён: успешно %1, с ошибкой %2").arg(ok).arg(failed));
        if (m_inspectRole == QLatin1String("source")) {
            refreshSource();
            if (sourceIid() != m_shownSource)
                m_sourceTimer->start();
            else if (m_stack->currentIndex() == TargetsPage)
                m_planTimer->start();
        } else {
            refreshTargets();
            requestPlan();
        }
        return;
    }
    m_finished = true;
    updateRunTotals();
    if (m_runAction == QLatin1String("save_image"))
        checkSaveFile();
    const QString title = m_runAction == QLatin1String("clone")        ? QStringLiteral("Клонирование")
                          : m_runAction == QLatin1String("save_image") ? QStringLiteral("Сохранение образа")
                                                                       : QStringLiteral("Проверка");
    const QString text = m_runAction == QLatin1String("save_image")
                             ? (ok ? QStringLiteral("Образ сохранён: %1").arg(saveFilePath())
                                   : aborted ? QStringLiteral("Сохранение образа прервано")
                                             : QStringLiteral("Образ не сохранён: %1").arg(str(m_runStates.value(sourceIid()), "error")))
                         : aborted ? QStringLiteral("%1 прервано: успешно %2, с ошибкой %3").arg(title).arg(ok).arg(failed)
                                 : QStringLiteral("%1 завершено: успешно %2, с ошибкой %3").arg(title).arg(ok).arg(failed);
    m_runStatus->setText(text);
    m_status->setText(text);
    m_log->appendPlainText(QStringLiteral("--- ") + text);
    if (m_runAction == QLatin1String("clone")) {
        // Разметка целей и источника изменилась: прежний анализ и план больше не годятся.
        for (const ClonePlanTarget &target : std::as_const(m_plan.targets))
            m_inspects.remove(target.iid);
        m_plan = {};
        refreshTargets();
        refreshPlanView();
    }
    updateNavigation();
}

} // namespace dno
