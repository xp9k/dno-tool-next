#include "ui/main/devicelist.h"

#include "ui/main/hostinfo.h"
#include "ui/common/icons.h"
#include "ui/common/naturalsort.h"
#include "ui/common/recoverystate.h"
#include "ui/main/thumbnails.h"
#include "ui/main/toolbars.h"

#include <QHBoxLayout>
#include <QItemSelectionModel>
#include <QLabel>
#include <QMenu>
#include <QMouseEvent>
#include <QApplication>
#include <QPainter>
#include <QTextLayout>
#include <QStandardItemModel>
#include <QStyledItemDelegate>
#include <QToolTip>
#include <QVBoxLayout>

#include <algorithm>

#include <cmath>

namespace dno {

namespace {

// Отметка записи перед подписью: запись (на хосте или трансляции на этот компьютер).
const QColor RecordingColor(220, 32, 32);
// Отметка неудачного задания DNO Recovery.
const QColor RecoveryProblemColor(230, 140, 0);

// Плитка фиксированного размера: размер элемента - ячейка сетки, иначе длинная подпись
// растягивала бы плитку, а текст сдвигался бы относительно значка.
class GridTileDelegate : public QStyledItemDelegate
{
public:
    using QStyledItemDelegate::QStyledItemDelegate;
    QSize sizeHint(const QStyleOptionViewItem &option, const QModelIndex &index) const override
    {
        const auto *view = qobject_cast<const QListView *>(parent());
        if (view && view->gridSize().isValid())
            return view->gridSize();
        return QStyledItemDelegate::sizeHint(option, index);
    }

    // Подпись хоста, который транслирует или записывается, начинается с отметки: точка рисуется
    // кругом по середине заглавных букв (знак «●» шрифт ставит у базовой линии), у записи красная;
    // остальной текст - как у стиля (перенос по словам, многоточие в последней строке, выравнивание).
    void paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const override
    {
        QStyleOptionViewItem opt(option);
        initStyleOption(&opt, index);
        // Отметки в начале подписи: запись (круг), затем DNO Recovery (ромб).
        struct Mark {
            QString text;
            bool diamond;
            QColor fill;  // пустой - цвет текста
        };
        QList<Mark> marks;
        QString rest = opt.text;
        const int kind = index.data(DeviceListView::RecordingRole).toInt();
        const QString recordingMark = QString::fromUtf8(hostinfo::RecordingMark);
        if (kind != int(hostinfo::Recording::None) && rest.startsWith(recordingMark)) {
            marks.append({recordingMark, false, kind == int(hostinfo::Recording::Record) ? RecordingColor : QColor()});
            rest = rest.mid(recordingMark.size());
        }
        const int recovery = index.data(DeviceListView::RecoveryRole).toInt();
        const QString recoveryMark = QString::fromUtf8(hostinfo::RecoveryMark);
        if (recovery != int(recoverystate::Mark::None) && rest.startsWith(recoveryMark))
            marks.append({recoveryMark, true, recovery == int(recoverystate::Mark::Problem) ? RecoveryProblemColor : QColor()});
        if (marks.isEmpty()) {
            QStyledItemDelegate::paint(painter, option, index);
            return;
        }
        QString prefix;
        for (const Mark &item : std::as_const(marks))
            prefix += item.text;
        const QWidget *widget = opt.widget;
        QStyle *style = widget ? widget->style() : QApplication::style();
        const QString text = opt.text;
        const QRect textRect = style->subElementRect(QStyle::SE_ItemViewItemText, &opt, widget);
        // Значок, выделение и рамка фокуса - стилем, без текста.
        opt.text.clear();
        style->drawControl(QStyle::CE_ItemViewItem, &opt, painter, widget);

        const int margin = style->pixelMetric(QStyle::PM_FocusFrameHMargin, nullptr, widget) + 1;
        const QRectF area = QRectF(textRect).adjusted(margin, 0, -margin, 0);
        const QFontMetricsF metrics(opt.font);
        QTextLayout layout(text, opt.font);
        QTextOption textOption;
        textOption.setWrapMode((opt.features & QStyleOptionViewItem::WrapText) ? QTextOption::WordWrap
                                                                               : QTextOption::ManualWrap);
        layout.setTextOption(textOption);
        struct Line {
            int start;
            int length;
            qreal height;
            qreal width;
        };
        QList<Line> laid;
        layout.beginLayout();
        for (QTextLine line = layout.createLine(); line.isValid(); line = layout.createLine()) {
            line.setLineWidth(area.width());
            laid.append({line.textStart(), line.textLength(), line.height(), line.naturalTextWidth()});
        }
        layout.endLayout();
        // Строки, которые помещаются по высоте; последняя видимая получает остаток текста с многоточием.
        QStringList lines;
        qreal height = 0;
        for (int i = 0; i < laid.size(); ++i) {
            const bool fits = i + 1 >= laid.size() || height + laid[i].height + laid[i + 1].height <= area.height();
            QString part = text.mid(laid[i].start, fits ? laid[i].length : -1);
            if (!fits || laid[i].width > area.width())
                part = metrics.elidedText(part.trimmed(), opt.textElideMode, area.width());
            lines << part;
            height += laid[i].height;
            if (!fits)
                break;
        }
        qreal y = area.top();
        if (opt.displayAlignment & Qt::AlignVCenter)
            y += (area.height() - height) / 2;
        else if (opt.displayAlignment & Qt::AlignBottom)
            y += area.height() - height;
        const QPalette::ColorGroup group = !(opt.state & QStyle::State_Enabled) ? QPalette::Disabled
                                           : !(opt.state & QStyle::State_Active) ? QPalette::Inactive
                                                                                : QPalette::Normal;
        const QColor color = opt.palette.color(group, (opt.state & QStyle::State_Selected) ? QPalette::HighlightedText
                                                                                         : QPalette::Text);
        painter->save();
        painter->setFont(opt.font);
        for (int i = 0; i < lines.size(); ++i) {
            const QString &part = lines[i];
            const qreal width = metrics.horizontalAdvance(part);
            qreal x = area.left();
            if (opt.displayAlignment & Qt::AlignHCenter)
                x += (area.width() - width) / 2;
            else if (opt.displayAlignment & Qt::AlignRight)
                x += area.width() - width;
            const QPointF base(x, y + metrics.ascent());
            if (i == 0 && part.startsWith(prefix)) {
                // Знаки отметок шрифт ставит у базовой линии: фигуры рисуются по середине заглавных букв.
                qreal left = x;
                const qreal side = std::max(4.0, metrics.capHeight() * 0.62);
                painter->setRenderHint(QPainter::Antialiasing);
                for (const Mark &item : std::as_const(marks)) {
                    const qreal advance = metrics.horizontalAdvance(item.text.left(1));
                    const QPointF center(left + advance / 2, base.y() - metrics.capHeight() / 2);
                    painter->setPen(Qt::NoPen);
                    painter->setBrush(item.fill.isValid() ? item.fill : color);
                    if (item.diamond) {
                        const qreal r = side * 0.62;
                        const QPointF points[4] = {center + QPointF(0, -r), center + QPointF(r, 0), center + QPointF(0, r),
                                                   center + QPointF(-r, 0)};
                        painter->drawPolygon(points, 4);
                    } else {
                        painter->drawEllipse(center, side / 2, side / 2);
                    }
                    left += metrics.horizontalAdvance(item.text);
                }
                painter->setPen(color);
                painter->drawText(QPointF(left, base.y()), part.mid(prefix.size()));
            } else {
                painter->setPen(color);
                painter->drawText(base, part);
            }
            y += laid[i].height;
        }
        painter->restore();
    }
};

const char *CountPillQss =
    "QLabel {"
    "  color: palette(window-text);"
    "  background: palette(window);"
    "  border: 1px solid palette(mid);"
    "  border-radius: 9px;"
    "  padding: 1px 8px;"
    "  font-size: 11px;"
    "  font-weight: 500;"
    "}";

class ClickableHeader : public QFrame
{
public:
    std::function<void()> onClick;

protected:
    void mousePressEvent(QMouseEvent *event) override
    {
        if (event->button() == Qt::LeftButton && onClick)
            onClick();
        QFrame::mousePressEvent(event);
    }
};

} // namespace

// --- SectionListView -------------------------------------------------------------------------

SectionListView::SectionListView(QWidget *parent) : QListView(parent)
{
    setFrameShape(QFrame::NoFrame);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
}

void SectionListView::setGrid(const QSize &grid)
{
    m_grid = grid;
    setGridSize(grid);
    updateGeometry();
}

QSize SectionListView::sizeHint() const
{
    if (!model() || !m_grid.isValid())
        return QSize(100, 100);
    const int count = model()->rowCount();
    if (count == 0)
        return QSize(100, m_grid.height());
    int width = parentWidget() ? parentWidget()->width() : 400;
    if (width <= 0)
        width = 400;
    const int columns = qMax(1, width / qMax(1, m_grid.width()));
    const int rows = (count + columns - 1) / columns;
    return QSize(width, rows * m_grid.height() + 4 * 2);
}

QSize SectionListView::minimumSizeHint() const
{
    if (!m_grid.isValid())
        return QSize(100, 100);
    return QSize(m_grid.width(), m_grid.height() + 4 * 2);
}

void SectionListView::resizeEvent(QResizeEvent *event)
{
    QListView::resizeEvent(event);
    updateGeometry();
}

void SectionListView::mousePressEvent(QMouseEvent *event)
{
    // Сообщить о нажатии до изменения выделения: обычный щелчок снимает выделение в
    // других секциях; Ctrl/Shift и ПКМ по выделенному хосту его сохраняют.
    bool keep = event->modifiers() & (Qt::ControlModifier | Qt::ShiftModifier);
    if (!keep && event->button() == Qt::RightButton) {
        const QModelIndex index = indexAt(event->position().toPoint());
        keep = index.isValid() && selectionModel() && selectionModel()->isSelected(index);
    }
    emit selectionPressed(this, keep);
    QListView::mousePressEvent(event);
}

// --- OnlineFilterProxy -----------------------------------------------------------------------

void OnlineFilterProxy::setOnlineOnly(bool on)
{
    changeFilter([&] { m_onlineOnly = on; });
}

bool OnlineFilterProxy::filterAcceptsRow(int row, const QModelIndex &parent) const
{
    if (!m_onlineOnly)
        return true;
    return sourceModel()->index(row, 0, parent).data(DeviceListView::OnlineRole).toBool();
}

// --- DeviceListView --------------------------------------------------------------------------

DeviceListView::DeviceListView(QWidget *parent) : QScrollArea(parent)
{
    setWidgetResizable(true);
    setFrameShape(QFrame::StyledPanel);
    m_container = new QWidget;
    m_layout = new QVBoxLayout(m_container);
    m_layout->setContentsMargins(4, 4, 4, 4);
    m_layout->setSpacing(6);
    m_layout->addStretch(1);
    setWidget(m_container);
}

int DeviceListView::pad() const
{
    // 32px -> 4, 64px -> 6, 128px -> 8, 256px -> 6, 512px -> 8.
    double base = std::sqrt(m_iconSize / 64.0) * 6;
    if (m_iconSize > 128)
        base /= 2.0;
    return qBound(4, static_cast<int>(base), 16);
}

void DeviceListView::updateGrid(Section &s)
{
    const int textHeight = s.view->fontMetrics().height();
    const int lines = qMax(1, static_cast<int>(m_captionFields.size()));
    s.view->setIconSize(QSize(m_iconSize, m_iconSize));
    s.view->setGrid(QSize(m_iconSize + pad(), m_iconSize + lines * textHeight + pad()));
}

DeviceListView::Section &DeviceListView::section(const QString &name)
{
    auto it = m_sections.find(name);
    if (it != m_sections.end())
        return *it;
    Section s;
    s.chevron = new QLabel(QStringLiteral("▾"));
    s.chevron->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Preferred);
    s.chevron->setAlignment(Qt::AlignCenter);
    s.chevron->setContentsMargins(2, 2, 2, 2);
    s.chevron->setFixedWidth(14);
    auto *title = new QLabel(name);
    title->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Preferred);
    title->setAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    title->setContentsMargins(2, 2, 2, 2);
    s.count = new QLabel(QStringLiteral("0/0"));
    s.count->setAlignment(Qt::AlignCenter);
    s.count->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    s.count->setStyleSheet(QLatin1String(CountPillQss));
    auto *line = new QFrame;
    line->setFrameShape(QFrame::HLine);
    line->setFrameShadow(QFrame::Sunken);
    auto *header = new ClickableHeader;
    header->setCursor(Qt::PointingHandCursor);
    auto *headerLayout = new QHBoxLayout(header);
    headerLayout->setContentsMargins(0, 0, 0, 0);
    headerLayout->setSpacing(4);
    headerLayout->addWidget(s.chevron);
    headerLayout->addWidget(title);
    headerLayout->addWidget(s.count);
    headerLayout->addWidget(line, 1);
    header->onClick = [this, name] { toggleCollapse(name); };

    s.view = new SectionListView;
    s.view->setItemDelegate(new GridTileDelegate(s.view));
    s.view->setViewMode(QListView::IconMode);
    s.view->setFlow(QListView::LeftToRight);
    s.view->setWrapping(true);
    s.view->setResizeMode(QListView::Adjust);
    s.view->setMovement(QListView::Snap);
    s.view->setSelectionMode(QAbstractItemView::ExtendedSelection);
    s.view->setContextMenuPolicy(Qt::CustomContextMenu);
    s.view->setUniformItemSizes(true);
    s.view->setWordWrap(true);
    s.view->setTextElideMode(Qt::ElideRight);
    s.view->setEditTriggers(QAbstractItemView::NoEditTriggers);
    s.model = new QStandardItemModel(s.view);
    s.proxy = new OnlineFilterProxy(s.view);
    s.proxy->setOnlineOnly(m_onlineOnly);
    s.proxy->setSourceModel(s.model);
    s.view->setModel(s.proxy);
    connect(s.view, &SectionListView::selectionPressed, this, [this](SectionListView *source, bool keep) {
        if (keep)
            return;
        for (const Section &other : std::as_const(m_sections)) {
            if (other.view != source)
                other.view->clearSelection();
        }
    });
    connect(s.view, &QWidget::customContextMenuRequested, this,
            [this, view = s.view](const QPoint &pos) { showMenu(view, pos); });
    connect(s.view, &QAbstractItemView::doubleClicked, this,
            [this](const QModelIndex &index) { emit hostDoubleClicked(index.data(IidRole).toString()); });

    s.widget = new QWidget;
    s.widget->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
    auto *layout = new QVBoxLayout(s.widget);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(2);
    layout->addWidget(header);
    layout->addWidget(s.view);
    m_layout->insertWidget(m_layout->count() - 1, s.widget);
    updateGrid(s);
    m_order.append(name);
    m_added.append(name);
    return *m_sections.insert(name, s);
}

void DeviceListView::setGroupOrder(const QString &order)
{
    const QString value = order == QLatin1String("name") ? order : QStringLiteral("added");
    if (value == m_groupOrder)
        return;
    m_groupOrder = value;
    applyGroupOrder();
}

void DeviceListView::applyGroupOrder()
{
    QStringList order = m_added;
    if (m_groupOrder == QLatin1String("name")) {
        // По алфавиту (естественный порядок); хосты без папки - в конце.
        const QString none = QStringLiteral("Нет категории");
        std::stable_sort(order.begin(), order.end(), [&none](const QString &a, const QString &b) {
            if ((a == none) != (b == none))
                return b == none;
            return naturalLess(a, b);
        });
    }
    if (order == m_order)
        return;
    m_order = order;
    for (int i = 0; i < m_order.size(); ++i) {
        QWidget *widget = m_sections.value(m_order.at(i)).widget;
        m_layout->removeWidget(widget);
        m_layout->insertWidget(i, widget);
    }
}

QString DeviceListView::captionFor(const QString &iid) const
{
    const QJsonObject host = m_hostData.value(iid);
    const QString text = hostinfo::captionText(host, m_captionFields, m_statuses.value(iid, false),
                                               m_info ? m_info->info(iid) : QJsonObject(),
                                               m_info && m_info->fetching(iid), m_userMode);
    // Хост записывается или транслирует: отметка перед подписью при любом наборе полей
    // (запись - красная, её рисует делегат плитки).
    QString mark = recordingMark(iid) != hostinfo::Recording::None ? QString::fromUtf8(hostinfo::RecordingMark)
                                                                   : QString();
    // Хост в DNO Recovery или с заданием Recovery: ромб после отметки записи.
    if (recoveryMark(iid) != int(recoverystate::Mark::None))
        mark += QString::fromUtf8(hostinfo::RecoveryMark);
    if (!text.isEmpty())
        return mark + text;
    // Пустые имя и адрес: адрес; пустые сведения (хост не в сети) - пустая подпись.
    for (const QString &field : m_captionFields) {
        if (hostinfo::isCollectedCaptionField(field))
            return mark + text;
    }
    return mark + host.value(QStringLiteral("host")).toString();
}

void DeviceListView::setHostInfo(HostInfoStore *store)
{
    m_info = store;
    connect(store, &HostInfoStore::updated, this, &DeviceListView::onHostInfoUpdated);
}

void DeviceListView::setInfoDisplay(const QStringList &tooltipFields, bool liveTooltip, const QString &userMode, int sshPort)
{
    m_tooltipFields = tooltipFields;
    m_liveTooltip = liveTooltip;
    m_userMode = userMode.isEmpty() ? QStringLiteral("login") : userMode;
    m_sshPort = sshPort > 0 ? sshPort : 22;
    for (const QString &iid : allIids())
        updateItem(iid);
}

QString DeviceListView::itemText(const QString &iid) const
{
    const QStandardItem *item = itemFor(iid);
    return item ? item->text() : QString();
}

void DeviceListView::onHostInfoUpdated(const QString &iid)
{
    const QStringList iids = iid.isEmpty() ? allIids() : QStringList{iid};
    for (const QString &one : iids)
        updateItem(one);
    // Ответ пришёл, пока курсор на этом хосте: подсказка перерисовывается.
    if (!QToolTip::isVisible())
        return;
    for (const QString &name : std::as_const(m_order)) {
        const Section &s = m_sections[name];
        const QPoint pos = s.view->viewport()->mapFromGlobal(QCursor::pos());
        if (!s.view->viewport()->rect().contains(pos))
            continue;
        const QModelIndex index = s.view->indexAt(pos);
        const QString hovered = index.data(IidRole).toString();
        if (!hovered.isEmpty() && iids.contains(hovered))
            QToolTip::showText(QCursor::pos(), toolTipFor(hovered), s.view);
    }
}

int DeviceListView::recoveryMark(const QString &iid) const
{
    if (!m_info)
        return int(recoverystate::Mark::None);
    return int(recoverystate::mark(m_info->recoveryAgent(iid), m_info->recoveryJob(iid)));
}

void DeviceListView::setMarkRoles(QStandardItem *item, const QString &iid) const
{
    const int recording = int(recordingMark(iid));
    if (item->data(RecordingRole).toInt() != recording || !item->data(RecordingRole).isValid())
        item->setData(recording, RecordingRole);
    const int recovery = recoveryMark(iid);
    if (item->data(RecoveryRole).toInt() != recovery || !item->data(RecoveryRole).isValid())
        item->setData(recovery, RecoveryRole);
}

hostinfo::Recording DeviceListView::recordingMark(const QString &iid) const
{
    if (!m_info)
        return hostinfo::Recording::None;
    // Запись трансляции на этот компьютер - тоже запись (красная отметка).
    if (m_info->localRecording(iid).value(QStringLiteral("active")).toBool())
        return hostinfo::Recording::Record;
    return hostinfo::remoteRecording(m_statuses.value(iid, false), m_info->info(iid));
}

QIcon DeviceListView::iconFor(const QString &iid) const
{
    if (m_thumbnailMode) {
        const auto thumb = m_thumbnails.constFind(iid);
        if (thumb != m_thumbnails.cend()) {
            if (!thumb->composed.isNull())
                return QIcon(thumb->composed);
            if (thumb->down)
                return icons::icon(QStringLiteral("veyon_down"));
        }
    }
    const auto it = m_statuses.constFind(iid);
    if (it == m_statuses.cend())
        return icons::icon(QStringLiteral("default"));
    return icons::icon(*it ? QStringLiteral("online") : QStringLiteral("offline"));
}

void DeviceListView::setHosts(const QList<CheckedHost> &hosts)
{
    const QStringList selectedList = selectedIids();
    const QSet<QString> selected(selectedList.begin(), selectedList.end());
    // Кадры хостов, которых больше нет в списке, не нужны.
    QSet<QString> present;
    for (const CheckedHost &host : hosts)
        present.insert(host.iid);
    for (const QString &iid : m_thumbnails.keys())
        if (!present.contains(iid))
            m_thumbnails.remove(iid);
    m_hostData.clear();
    QHash<QString, QList<CheckedHost>> byCategory;
    QStringList order;
    for (const CheckedHost &host : hosts) {
        // Категория - путь папок через « -> »; без папки - «Нет категории».
        const QString category = host.folderPath.isEmpty() ? QStringLiteral("Нет категории")
                                                           : host.folderPath.join(QStringLiteral(" -> "));
        if (!byCategory.contains(category))
            order.append(category);
        byCategory[category].append(host);
    }
    // Пустые категории удаляются, новые добавляются в конец.
    for (const QString &name : QStringList(m_order)) {
        if (!byCategory.contains(name)) {
            Section s = m_sections.take(name);
            s.widget->deleteLater();
            m_order.removeAll(name);
            m_added.removeAll(name);
            m_collapsed.remove(name);
            m_autoCollapsed.remove(name);
        }
    }
    for (const QString &name : order) {
        Section &s = section(name);
        s.model->clear();
        // Хост встаёт перед первым с большим естественным ключом имени,
        // то есть устойчивая сортировка по имени.
        QList<CheckedHost> hostsInSection = byCategory.value(name);
        std::stable_sort(hostsInSection.begin(), hostsInSection.end(), [](const CheckedHost &a, const CheckedHost &b) {
            return naturalLess(a.host.value(QStringLiteral("name")).toString(), b.host.value(QStringLiteral("name")).toString());
        });
        for (const CheckedHost &host : std::as_const(hostsInSection)) {
            m_hostData.insert(host.iid, host.host);
            auto *item = new QStandardItem(iconFor(host.iid), captionFor(host.iid));
            setMarkRoles(item, host.iid);
            item->setData(host.iid, IidRole);
            item->setData(m_statuses.value(host.iid, false), OnlineRole);
            item->setToolTip(toolTipFor(host.iid));
            s.model->appendRow(item);
        }
        for (int row = 0; row < s.proxy->rowCount(); ++row) {
            const QModelIndex index = s.proxy->index(row, 0);
            if (selected.contains(index.data(IidRole).toString()))
                s.view->selectionModel()->select(index, QItemSelectionModel::Select);
        }
        updateCount(name);
        s.view->updateGeometry();
    }
    applyGroupOrder();
    setOnlineOnly(m_onlineOnly);
}

void DeviceListView::setStatuses(const QHash<QString, bool> &statuses)
{
    m_statuses = statuses;
    for (const QString &name : std::as_const(m_order)) {
        Section &s = m_sections[name];
        for (int row = 0; row < s.model->rowCount(); ++row) {
            QStandardItem *item = s.model->item(row);
            const QString iid = item->data(IidRole).toString();
            const bool online = m_statuses.value(iid, false);
            // 0 - неизвестно, 1 - не в сети, 2 - в сети: иконка меняется только при смене.
            const int state = m_statuses.contains(iid) ? 1 + int(online) : 0;
            if (item->data(Qt::UserRole + 50).toInt() != state || !item->data(Qt::UserRole + 50).isValid()) {
                auto thumb = m_thumbnails.find(iid);
                if (!online && thumb != m_thumbnails.end()) {
                    // Хост не в сети: кадр не показывается при правиле «только в сети»,
                    // иначе снимается только значок недоступного источника.
                    if (m_thumbnailRequireOnline)
                        m_thumbnails.erase(thumb);
                    else
                        thumb->down = false;
                }
                item->setIcon(iconFor(iid));
                item->setData(online, OnlineRole);
                // Сведения в подписи и подсказке есть только у хоста в сети.
                item->setText(captionFor(iid));
                setMarkRoles(item, iid);
                item->setToolTip(toolTipFor(iid));
                item->setData(state, Qt::UserRole + 50);
            }
        }
        updateCount(name);
    }
    if (m_onlineOnly)
        setOnlineOnly(true);
}

void DeviceListView::updateCount(const QString &name)
{
    Section &s = m_sections[name];
    int online = 0;
    for (int row = 0; row < s.model->rowCount(); ++row)
        online += s.model->item(row)->data(OnlineRole).toBool() ? 1 : 0;
    s.count->setText(QStringLiteral("%1/%2").arg(online).arg(s.model->rowCount()));
}

int DeviceListView::sectionCount(const QString &category) const
{
    const auto it = m_sections.constFind(category);
    return it == m_sections.cend() ? -1 : it->model->rowCount();
}

QString DeviceListView::headerCountText(const QString &category) const
{
    const auto it = m_sections.constFind(category);
    return it == m_sections.cend() ? QString() : it->count->text();
}

void DeviceListView::setIconSize(int size)
{
    m_iconSize = qBound(32, size, 512);
    for (Section &s : m_sections)
        updateGrid(s);
    refreshThumbnails();
}

void DeviceListView::setCaptionFields(const QStringList &fields)
{
    m_captionFields = fields.isEmpty() ? QStringList{QStringLiteral("name")} : fields;
    for (Section &s : m_sections)
        updateGrid(s);
}

void DeviceListView::setOnlineOnly(bool on)
{
    // Включение сворачивает группы без онлайн-хостов, выключение разворачивает только их.
    m_onlineOnly = on;
    for (const QString &name : std::as_const(m_order)) {
        Section &s = m_sections[name];
        s.proxy->setOnlineOnly(on);
        if (on && s.proxy->rowCount() == 0 && !m_collapsed.contains(name))
            setCollapsed(name, true, true);
        else if (m_autoCollapsed.contains(name) && (!on || s.proxy->rowCount() > 0))
            setCollapsed(name, false, true);
        s.view->updateGeometry();
    }
}

void DeviceListView::toggleCollapse(const QString &name)
{
    setCollapsed(name, !m_collapsed.contains(name), false);
}

void DeviceListView::setCollapsed(const QString &name, bool collapsed, bool automatic)
{
    Section &s = m_sections[name];
    if (collapsed) {
        m_collapsed.insert(name);
        if (automatic)
            m_autoCollapsed.insert(name);
    } else {
        m_collapsed.remove(name);
        m_autoCollapsed.remove(name);
    }
    s.view->setVisible(!collapsed);
    s.chevron->setText(collapsed ? QStringLiteral("▸") : QStringLiteral("▾"));
}

QStringList DeviceListView::selectedIids() const
{
    QStringList iids;
    for (const QString &name : m_order) {
        const Section &s = m_sections[name];
        for (const QModelIndex &index : s.view->selectionModel()->selectedIndexes())
            iids.append(index.data(IidRole).toString());
    }
    return iids;
}

// --- Контекстное меню списка -----------------------------------------------------------------

QStandardItem *DeviceListView::itemFor(const QString &iid) const
{
    for (const QString &name : m_order) {
        const Section &s = m_sections[name];
        for (int row = 0; row < s.model->rowCount(); ++row) {
            QStandardItem *item = s.model->item(row);
            if (item->data(IidRole).toString() == iid)
                return item;
        }
    }
    return nullptr;
}

QString DeviceListView::toolTipFor(const QString &iid) const
{
    const QString base = hostinfo::tooltipText(m_hostData.value(iid), m_tooltipFields, m_sshPort, m_liveTooltip,
                                               m_statuses.value(iid, false), m_info ? m_info->info(iid) : QJsonObject(),
                                               m_info && m_info->fetching(iid),
                                               m_info ? m_info->localRecording(iid) : QJsonObject());
    // Состояние DNO Recovery и ошибка источника дописываются к обычной подсказке хоста.
    QString text = base;
    if (m_info) {
        const QString recovery = recoverystate::stateText(m_info->recoveryAgent(iid), m_info->recoveryJob(iid));
        if (!recovery.isEmpty())
            text += QLatin1Char('\n') + recovery;
    }
    const auto thumb = m_thumbnails.constFind(iid);
    if (!m_thumbnailMode || thumb == m_thumbnails.cend() || thumb->error.isEmpty())
        return text;
    return text + QLatin1Char('\n') + thumb->error;
}

void DeviceListView::updateItem(const QString &iid)
{
    if (QStandardItem *item = itemFor(iid)) {
        item->setIcon(iconFor(iid));
        const QString caption = captionFor(iid);
        if (item->text() != caption)
            item->setText(caption);
        setMarkRoles(item, iid);
        item->setToolTip(toolTipFor(iid));
    }
}

void DeviceListView::setThumbnailMode(bool on)
{
    m_thumbnailMode = on;
    if (!on)
        m_thumbnails.clear();
    for (const QString &iid : allIids())
        updateItem(iid);
}

void DeviceListView::setThumbnailStyle(bool plain)
{
    if (m_thumbnailPlain == plain)
        return;
    m_thumbnailPlain = plain;
    refreshThumbnails();
}

void DeviceListView::refreshThumbnails()
{
    for (auto it = m_thumbnails.begin(); it != m_thumbnails.end(); ++it) {
        if (it->frame.isNull())
            continue;
        it->composed = thumbs::compose(it->frame, m_iconSize, m_iconSize, m_thumbnailPlain);
        updateItem(it.key());
    }
}

void DeviceListView::applyThumbnail(const QString &iid, const QString &status, const QString &backend,
                                    const QByteArray &data)
{
    // busy: захват этого источника уже идёт или отложен ядром, это не ошибка: прежний кадр
    // (или прежнее состояние) остаётся до следующего такта.
    if (!m_thumbnailMode || status == QLatin1String("cancelled") || status == QLatin1String("busy") || !itemFor(iid))
        return;
    QPixmap frame;
    QString problem = status;
    if (status == QLatin1String("ok")) {
        if (frame.loadFromData(data) && !frame.isNull())
            problem.clear();
        else
            problem = QStringLiteral("protocol_error");
    }
    if (problem == QLatin1String("offline")) {
        // Непригодный прежний кадр убирается, обычные значки в сети и не в сети остаются.
        m_thumbnails.remove(iid);
    } else if (!problem.isEmpty()) {
        // Источник недоступен: хост не помечается как не в сети.
        Thumbnail &thumb = m_thumbnails[iid];
        thumb.frame = QPixmap();
        thumb.composed = QPixmap();
        thumb.error = thumbs::errorText(backend, problem);
        thumb.down = m_statuses.value(iid, false);
    } else {
        Thumbnail &thumb = m_thumbnails[iid];
        thumb.frame = frame;
        thumb.composed = thumbs::compose(frame, m_iconSize, m_iconSize, m_thumbnailPlain);
        thumb.error.clear();
        thumb.down = false;
    }
    updateItem(iid);
}

bool DeviceListView::hasThumbnail(const QString &iid) const
{
    const auto it = m_thumbnails.constFind(iid);
    return it != m_thumbnails.cend() && !it->composed.isNull();
}

QString DeviceListView::thumbnailError(const QString &iid) const
{
    const auto it = m_thumbnails.constFind(iid);
    return it == m_thumbnails.cend() ? QString() : it->error;
}

QIcon DeviceListView::itemIcon(const QString &iid) const
{
    const QStandardItem *item = itemFor(iid);
    return item ? item->icon() : QIcon();
}

QString DeviceListView::itemToolTip(const QString &iid) const
{
    const QStandardItem *item = itemFor(iid);
    return item ? item->toolTip() : QString();
}

QStringList DeviceListView::allIids() const
{
    QStringList iids;
    for (const QString &name : m_order) {
        const Section &s = m_sections[name];
        for (int row = 0; row < s.model->rowCount(); ++row)
            iids.append(s.model->item(row)->data(IidRole).toString());
    }
    return iids;
}

SectionListView *DeviceListView::sectionView(const QString &category) const
{
    const auto it = m_sections.constFind(category);
    return it == m_sections.constEnd() ? nullptr : it->view;
}

void DeviceListView::addTaskActions(QMenu *menu, const QJsonArray &items, const QStringList &iids)
{
    // Дерево задач в меню. Задача уходит целиком, с флагом общей сессии.
    for (const QJsonValue &value : items) {
        if (!value.isObject())
            continue;
        const QJsonObject item = value.toObject();
        if (item.contains(QStringLiteral("name")) && item.contains(QStringLiteral("commands"))) {
            QAction *action = menu->addAction(icons::icon(QStringLiteral("command")),
                                              item.value(QStringLiteral("name")).toString(QStringLiteral("Без имени")));
            // Задача без шагов в меню есть, но ничего не делает.
            if (!item.value(QStringLiteral("commands")).toArray().isEmpty()) {
                connect(action, &QAction::triggered, this, [this, iids, item] { emit taskRequested(iids, item); });
            }
        } else if (item.size() == 1) {
            const QString name = item.keys().first();
            const QJsonValue children = item.value(name);
            if (children.isArray()) {
                QMenu *sub = menu->addMenu(name);
                sub->setIcon(icons::icon(QStringLiteral("folder")));
                addTaskActions(sub, children.toArray(), iids);
            }
        }
    }
}

QMenu *DeviceListView::buildMenu(SectionListView *view, const QPoint &pos)
{
    const QModelIndex index = view->indexAt(pos);
    if (!index.isValid())
        return nullptr;  // по пустому месту меню нет
    const QString clicked = index.data(IidRole).toString();
    const QStringList selected = selectedIids();
    // ПКМ по одному из нескольких выделенных хостов - групповое меню.
    const bool multi = selected.size() > 1 && selected.contains(clicked);
    const QStringList targets = multi ? selected : QStringList{clicked};
    // Хост удалённой ноды: его сеть оператору напрямую недоступна, инструменты с прямым
    // SSH скрыты; команды, «Управление», VNC, Veyon и сведения идут через ноду.
    const QString node = nodeOfRef(clicked);
    const bool remote = !node.isEmpty();
    auto *menu = new QMenu(this);
    menu->setToolTipsVisible(true);
    auto addSub = [menu](const QString &iconKey, const QString &title) {
        QMenu *sub = menu->addMenu(icons::icon(iconKey), title);
        sub->setToolTipsVisible(true);
        return sub;
    };
    if (multi) {
        QAction *header = menu->addAction(QStringLiteral("Выбрано хостов: %1").arg(selected.size()));
        header->setEnabled(false);
        menu->addSeparator();
    }
    QMenu *run = addSub(QStringLiteral("command"), QStringLiteral("Выполнить команду"));
    QAction *custom = run->addAction(icons::icon(QStringLiteral("command")), QStringLiteral("Своя команда…"));
    connect(custom, &QAction::triggered, this, [this, targets] { emit customCommandRequested(targets); });
    run->addSeparator();
    addTaskActions(run, m_tasks, targets);
    menu->addSeparator();
    if (!multi) {
        if (!remote) {
            QAction *terminal = menu->addAction(icons::icon(QStringLiteral("menu_terminal")), QStringLiteral("Открыть в терминале"));
            connect(terminal, &QAction::triggered, this, [this, clicked] { emit terminalRequested(clicked); });
            QAction *sftp = menu->addAction(icons::icon(QStringLiteral("menu_sftp")), QStringLiteral("Обмен файлами"));
            connect(sftp, &QAction::triggered, this, [this, clicked] { emit sftpRequested(clicked); });
            QAction *kde = menu->addAction(icons::icon(QStringLiteral("menu_kde")), QStringLiteral("Настройки KDE"));
            kde->setStatusTip(QStringLiteral("Управление настройками KDE на удалённой машине"));
            connect(kde, &QAction::triggered, this, [this, clicked] { emit kdeRequested(clicked); });
        }
        QAction *info = menu->addAction(icons::icon(QStringLiteral("menu_info")), QStringLiteral("Информация об устройстве"));
        connect(info, &QAction::triggered, this, [this, clicked] { emit deviceInfoRequested(clicked); });
        if (!remote) {
            QAction *recording = menu->addAction(icons::icon(QStringLiteral("menu_recording")), QStringLiteral("Удалённая запись"));
            connect(recording, &QAction::triggered, this, [this, clicked] { emit recordingRequested(clicked); });
            QAction *polkit = menu->addAction(icons::icon(QStringLiteral("menu_polkit")), QStringLiteral("Редактор политик"));
            connect(polkit, &QAction::triggered, this, [this, clicked] { emit polkitRequested(clicked); });
        }
        menu->addSeparator();
    }
    // «Управление» видно всегда: функции идут по SSH, UDP и DBus, Veyon не нужен.
    QMenu *control = addSub(QStringLiteral("menu_veyon_control"), QStringLiteral("Управление"));
    bool first = true;
    for (const auto &group : controlFeatureGroups()) {
        if (!first)
            control->addSeparator();
        first = false;
        for (const auto &feature : group) {
            QAction *action = control->addAction(icons::icon(feature.iconKey), feature.text);
            const QString token = feature.token;
            if (multi)
                connect(action, &QAction::triggered, this, [this, targets, token] { emit groupFeatureRequested(targets, token); });
            else
                connect(action, &QAction::triggered, this, [this, clicked, token] { emit featureRequested(clicked, token); });
        }
    }
    if (!multi && (!remote || m_reachableNodes.contains(node))) {
        // Подменю «VNC» общее для x11vnc, kmsvnc и KRFB: сервер на хосте определяется
        // по SSH при смене пароля и перезапуске. У хоста ноды окно VNC идёт через туннель
        // ядра и ноды, браузер - через веб-сервер ноды; подменю есть, пока нода на связи.
        QMenu *vnc = addSub(QStringLiteral("menu_krfb"), QStringLiteral("VNC"));
        auto addVnc = [this, vnc, clicked](const QString &iconKey, const QString &text, const QString &action) {
            QAction *item = vnc->addAction(icons::icon(iconKey), text);
            connect(item, &QAction::triggered, this, [this, clicked, action] { emit vncRequested(clicked, action); });
        };
        addVnc(QStringLiteral("menu_veyon_view"), QStringLiteral("Просмотр экрана"), QStringLiteral("view"));
        addVnc(QStringLiteral("menu_veyon_control"), QStringLiteral("Управление"), QStringLiteral("control"));
        addVnc(QStringLiteral("menu_terminal"), QStringLiteral("Открыть в браузере"), QStringLiteral("browser"));
        vnc->addSeparator();
        addVnc(QStringLiteral("menu_credentials"), QStringLiteral("Сменить пароль VNC"), QStringLiteral("password"));
        addVnc(QStringLiteral("veyon_restart_service"), QStringLiteral("Перезапустить VNC"), QStringLiteral("restart"));
    }
    if (!multi) {
        // Подменю «Veyon» - только при доступном Veyon: функции WebAPI и окна Veyon. У хоста
        // ноды функции выполняет Veyon ноды: подменю есть, пока нода на связи.
        if (remote ? m_reachableNodes.contains(node) : m_veyonAvailable) {
            QMenu *veyon = addSub(QStringLiteral("menu_veyon"), QStringLiteral("Veyon"));
            QAction *view = veyon->addAction(icons::icon(QStringLiteral("menu_veyon_view")), QStringLiteral("Просмотр экрана"));
            connect(view, &QAction::triggered, this, [this, clicked] { emit veyonAccessRequested(clicked, QStringLiteral("view")); });
            QAction *control = veyon->addAction(icons::icon(QStringLiteral("menu_veyon_control")), QStringLiteral("Управление"));
            connect(control, &QAction::triggered, this,
                    [this, clicked] { emit veyonAccessRequested(clicked, QStringLiteral("control")); });
            for (const auto &group : veyonFeatureGroups()) {
                veyon->addSeparator();
                for (const auto &feature : group) {
                    QAction *action = veyon->addAction(icons::icon(feature.iconKey), veyonFeatureMenuText(feature));
                    const QString token = feature.token;
                    connect(action, &QAction::triggered, this, [this, clicked, token] { emit featureRequested(clicked, token); });
                }
            }
        }
    }
    return menu;
}

void DeviceListView::showMenu(SectionListView *view, const QPoint &pos)
{
    QMenu *menu = buildMenu(view, pos);
    if (!menu)
        return;
    menu->exec(view->viewport()->mapToGlobal(pos));
    menu->deleteLater();
}

} // namespace dno
