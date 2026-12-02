#include "ui/commands/taskcombo.h"

#include "ui/common/icons.h"

#include <QBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QMouseEvent>
#include <QPainter>
#include <QScreen>
#include <QSignalBlocker>
#include <QStyleOptionFrame>

namespace dno {

namespace {

// Разделитель сегментов пути и символ обрезки начала.
const QString PathSeparator = QStringLiteral(" → ");
const QString Ellipsis = QStringLiteral("…");
// Во сколько раз открытый список выше стандартного комбобокса (3, укорочено на 30%).
constexpr double PopupHeightFactor = 2.1;

bool isTask(const QJsonObject &item)
{
    return item.contains(QStringLiteral("name")) && item.contains(QStringLiteral("commands"));
}

QJsonObject taskData(const QModelIndex &index)
{
    return index.data(TaskDataRole).toJsonObject();
}

bool hasTask(const QModelIndex &index)
{
    return index.data(TaskDataRole).isValid();
}

} // namespace

// --- TaskPathLineEdit ---------------------------------------------------------------

TaskPathLineEdit::TaskPathLineEdit(QWidget *parent) : QLineEdit(parent) {}

void TaskPathLineEdit::setPathSegments(const QList<Segment> &segments)
{
    m_segments = segments;
    // Текст очищается, чтобы подсказка не перекрывала отрисовку пути.
    QLineEdit::setText(QString());
    update();
}

void TaskPathLineEdit::clearSegments()
{
    m_segments.clear();
    QLineEdit::setText(QString());
    update();
}

QRect TaskPathLineEdit::contentRect() const
{
    const QMargins m = textMargins();
    QStyleOptionFrame opt;
    initStyleOption(&opt);
    const int fw = style()->pixelMetric(QStyle::PM_DefaultFrameWidth, &opt, this);
    return rect().adjusted(fw + m.left(), fw + m.top(), -fw - m.right(), -fw - m.bottom());
}

void TaskPathLineEdit::paintEvent(QPaintEvent *event)
{
    if (m_segments.isEmpty()) {
        // Нет сегментов: QLineEdit сам рисует подсказку.
        QLineEdit::paintEvent(event);
        return;
    }
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setRenderHint(QPainter::SmoothPixmapTransform, true);

    QStyleOptionFrame opt;
    initStyleOption(&opt);
    style()->drawPrimitive(QStyle::PE_FrameLineEdit, &opt, &painter, this);

    const QRect content = contentRect();
    if (content.width() <= 0 || content.height() <= 0)
        return;

    const QFontMetrics fm = fontMetrics();
    const QSize iconSize(fm.height() + 2, fm.height() + 2);
    const int sepW = fm.horizontalAdvance(PathSeparator);
    const int availW = content.width();
    auto segmentWidth = [&](const Segment &segment) {
        int w = 0;
        if (!segment.icon.isNull())
            w += iconSize.width() + 2;
        return w + fm.horizontalAdvance(segment.text);
    };

    int totalW = 0;
    QList<int> widths;
    for (const Segment &segment : m_segments) {
        widths.append(segmentWidth(segment));
        totalW += widths.last();
    }
    totalW += sepW * (m_segments.size() - 1);

    struct Visible {
        QIcon icon;
        QString text;
    };
    QList<Visible> visible;
    bool prefixEllipsis = false;
    if (totalW <= availW) {
        for (const Segment &segment : m_segments)
            visible.append({segment.icon, segment.text});
    } else {
        // Обрезается начало: сегменты набираются справа налево, начиная с листа.
        const int n = m_segments.size();
        QList<int> kept;
        int running = 0;
        for (int i = n - 1; i >= 0; --i) {
            const int add = kept.isEmpty() ? widths[i] : sepW + widths[i];
            if (running + add > availW)
                break;
            kept.prepend(i);
            running += add;
        }
        if (kept.isEmpty()) {
            // Не помещается даже лист: только он, текст обрезан хвостом.
            const Segment &leaf = m_segments.last();
            const int iconW = leaf.icon.isNull() ? 0 : iconSize.width() + 2;
            visible.append({leaf.icon, fm.elidedText(leaf.text, Qt::ElideRight, availW - iconW)});
        } else {
            for (int i : kept)
                visible.append({m_segments[i].icon, m_segments[i].text});
            if (kept.first() > 0) {
                const int need = fm.horizontalAdvance(Ellipsis) + sepW;
                if (running + need <= availW) {
                    prefixEllipsis = true;
                } else if (visible.size() > 1) {
                    visible.removeFirst();
                    prefixEllipsis = true;
                }
            }
        }
    }

    painter.setPen(palette().color(QPalette::Text));
    int x = content.left();
    const int flags = Qt::AlignVCenter | Qt::AlignLeft;
    auto drawTextAt = [&](int px, const QString &s) {
        const QRect r(px, content.top(), fm.horizontalAdvance(s), content.height());
        painter.drawText(r, flags, s);
        return r.width();
    };
    if (prefixEllipsis) {
        x += drawTextAt(x, Ellipsis);
        x += drawTextAt(x, PathSeparator);
    }
    for (int idx = 0; idx < visible.size(); ++idx) {
        const Visible &segment = visible[idx];
        if (!segment.icon.isNull()) {
            const QPixmap pix = segment.icon.pixmap(iconSize);
            if (!pix.isNull()) {
                const QRectF slot(x, content.center().y() - iconSize.height() / 2.0, iconSize.width(),
                                  iconSize.height());
                painter.drawPixmap(slot, pix, QRectF(0, 0, pix.width(), pix.height()));
                x += iconSize.width() + 2;
            }
        }
        x += drawTextAt(x, segment.text);
        if (idx < visible.size() - 1)
            x += drawTextAt(x, PathSeparator);
    }
}

// --- TaskTreeView -------------------------------------------------------------------

TaskTreeView::TaskTreeView(TaskComboBox *combo) : QTreeView(combo), m_combo(combo) {}

void TaskTreeView::mousePressEvent(QMouseEvent *event)
{
    const QModelIndex index = indexAt(event->position().toPoint());
    if (index.isValid() && hasTask(index)) {
        // Задача: закрыть список и показать путь.
        m_combo->hidePopup();
        m_combo->selectTaskAt(index);
        event->accept();
        return;
    }
    // Категории и пустое место - стандартное поведение.
    QTreeView::mousePressEvent(event);
}

// --- TaskTreeModel ------------------------------------------------------------------

TaskTreeModel::TaskTreeModel(QObject *parent) : QStandardItemModel(parent) {}

void TaskTreeModel::loadData(const QJsonArray &data)
{
    clear();
    populate(invisibleRootItem(), data);
    if (auto *combo = qobject_cast<TaskComboBox *>(QObject::parent()))
        combo->treeView()->collapseAll();
}

void TaskTreeModel::populate(QStandardItem *parent, const QJsonArray &data)
{
    for (const QJsonValue &value : data) {
        if (!value.isObject())
            continue;
        QJsonObject item = value.toObject();
        if (isTask(item)) {
            auto *taskItem = new QStandardItem(item.value(QStringLiteral("name")).toString(QStringLiteral("Без имени")));
            taskItem->setIcon(icons::icon(QStringLiteral("command")));
            taskItem->setEditable(false);
            taskItem->setSelectable(true);
            // Старый формат шагов (строки) читается как SSH-шаги.
            const QJsonArray commands = item.value(QStringLiteral("commands")).toArray();
            if (!commands.isEmpty() && !commands.first().isObject()) {
                QJsonArray converted;
                for (const QJsonValue &cmd : commands)
                    converted.append(QJsonObject{{QStringLiteral("type"), QStringLiteral("ssh")},
                                                 {QStringLiteral("text"), cmd.toString()}});
                item.insert(QStringLiteral("commands"), converted);
            }
            taskItem->setData(item, TaskDataRole);
            QString description = item.value(QStringLiteral("description")).toString();
            const QJsonArray params = item.value(QStringLiteral("params")).toArray();
            if (!params.isEmpty()) {
                QStringList names;
                for (const QJsonValue &param : params)
                    names.append(param.toString());
                description += QStringLiteral("\nПараметры: ") + names.join(QStringLiteral(", "));
            }
            taskItem->setToolTip(description);
            parent->appendRow(taskItem);
        } else if (item.size() == 1) {
            const QString name = item.keys().first();
            const QJsonValue children = item.value(name);
            if (children.isArray()) {
                auto *category = new QStandardItem(name);
                category->setEditable(false);
                category->setSelectable(false);
                category->setIcon(icons::icon(QStringLiteral("folder")));
                parent->appendRow(category);
                populate(category, children.toArray());
            }
        }
    }
}

void TaskTreeModel::refreshIcons()
{
    const QIcon command = icons::icon(QStringLiteral("command"));
    const QIcon folder = icons::icon(QStringLiteral("folder"));
    std::function<void(QStandardItem *)> walk = [&](QStandardItem *parent) {
        for (int row = 0; row < parent->rowCount(); ++row) {
            QStandardItem *child = parent->child(row);
            if (!child)
                continue;
            child->setIcon(child->data(TaskDataRole).isValid() ? command : folder);
            if (child->hasChildren())
                walk(child);
        }
    };
    walk(invisibleRootItem());
}

QModelIndex TaskTreeModel::findFirstTask(const QModelIndex &parent) const
{
    for (int row = 0; row < rowCount(parent); ++row) {
        const QModelIndex idx = index(row, 0, parent);
        if (hasTask(idx))
            return idx;
        if (hasChildren(idx)) {
            const QModelIndex found = findFirstTask(idx);
            if (found.isValid())
                return found;
        }
    }
    return {};
}

QModelIndex TaskTreeModel::findTaskByIid(const QString &iid, const QModelIndex &parent) const
{
    if (iid.isEmpty())
        return {};
    for (int row = 0; row < rowCount(parent); ++row) {
        const QModelIndex idx = index(row, 0, parent);
        if (hasTask(idx) && taskData(idx).value(QStringLiteral("iid")).toString() == iid)
            return idx;
        if (hasChildren(idx)) {
            const QModelIndex found = findTaskByIid(iid, idx);
            if (found.isValid())
                return found;
        }
    }
    return {};
}

// --- TaskFilterProxyModel -----------------------------------------------------------

TaskFilterProxyModel::TaskFilterProxyModel(QObject *parent) : FilterProxyModel(parent)
{
    setRecursiveFilteringEnabled(true);
    // Сортировки нет: порядок задаёт исходная модель.
    setDynamicSortFilter(true);
}

void TaskFilterProxyModel::setQuery(const QString &text)
{
    const QString query = text.toCaseFolded();
    if (query == m_query)
        return;
    changeFilter([&] { m_query = query; });
}

bool TaskFilterProxyModel::filterAcceptsRow(int sourceRow, const QModelIndex &sourceParent) const
{
    if (m_query.isEmpty())
        return true;
    const QAbstractItemModel *src = sourceModel();
    if (!src)
        return false;
    const QModelIndex index = src->index(sourceRow, 0, sourceParent);
    if (!index.isValid() || !hasTask(index))
        return false;  // папки показывает рекурсивная фильтрация
    const QString name = index.data(Qt::DisplayRole).toString();
    if (name.toCaseFolded().contains(m_query))
        return true;
    QStringList parts{name};
    for (QModelIndex parent = index.parent(); parent.isValid(); parent = parent.parent())
        parts.append(parent.data(Qt::DisplayRole).toString());
    std::reverse(parts.begin(), parts.end());
    return parts.join(QLatin1Char(' ')).toCaseFolded().contains(m_query);
}

// --- TaskComboBox -------------------------------------------------------------------

TaskComboBox::TaskComboBox(QWidget *parent) : QComboBox(parent)
{
    m_model = new TaskTreeModel(this);
    m_filter = new TaskFilterProxyModel(this);
    m_filter->setSourceModel(m_model);
    m_tree = new TaskTreeView(this);
    m_tree->setHeaderHidden(true);
    // Комбобокс и дерево смотрят через прокси: фильтр не трогает данные.
    setModel(m_filter);
    setView(m_tree);
    setInsertPolicy(QComboBox::NoInsert);
    setEditable(true);
    m_pathEdit = new TaskPathLineEdit(this);
    setLineEdit(m_pathEdit);
    m_pathEdit->setReadOnly(true);
    m_pathEdit->installEventFilter(this);
    setPlaceholderText(QStringLiteral("Выберите задачу..."));
}

bool TaskComboBox::eventFilter(QObject *watched, QEvent *event)
{
    // Щелчок по строке открывает список.
    if (watched == lineEdit() && event->type() == QEvent::MouseButtonPress) {
        showPopup();
        return true;
    }
    // Поиск: Esc очищает запрос (второй Esc закрывает), Enter выбирает первую задачу.
    if (m_filterEdit && watched == m_filterEdit && event->type() == QEvent::KeyPress) {
        const int key = static_cast<QKeyEvent *>(event)->key();
        if (key == Qt::Key_Escape) {
            if (!m_filterEdit->text().isEmpty())
                m_filterEdit->clear();
            else
                hidePopup();
            return true;
        }
        if (key == Qt::Key_Return || key == Qt::Key_Enter) {
            selectFirstVisible();
            return true;
        }
    }
    return QComboBox::eventFilter(watched, event);
}

void TaskComboBox::setFilterText(const QString &text)
{
    m_filter->setQuery(text);
    if (m_filterEdit) {
        const QSignalBlocker blocker(m_filterEdit);
        m_filterEdit->setText(text);
    }
    applyFilterVisibility();
}

QString TaskComboBox::filterText() const
{
    return m_filterEdit ? m_filterEdit->text() : QString();
}

void TaskComboBox::clearFilter()
{
    if (m_filterEdit) {
        const QSignalBlocker blocker(m_filterEdit);
        m_filterEdit->clear();
    }
    m_filter->setQuery(QString());
    applyFilterVisibility();
}

void TaskComboBox::onFilterTextChanged(const QString &text)
{
    m_filter->setQuery(text);
    applyFilterVisibility();
}

void TaskComboBox::applyFilterVisibility()
{
    // При поиске дерево раскрыто, без него свёрнуто.
    if (!m_filter->query().isEmpty())
        m_tree->expandAll();
    else
        m_tree->collapseAll();
    updateEmptyState();
}

void TaskComboBox::updateEmptyState()
{
    if (!m_filterEdit || !m_filterEmpty)
        return;
    const bool empty = m_filter->rowCount() == 0;
    m_filterEmpty->setVisible(empty);
    m_tree->setVisible(!empty);
}

void TaskComboBox::ensureFilterWidgets()
{
    if (!m_filterEdit) {
        auto *edit = new QLineEdit;
        edit->setPlaceholderText(QStringLiteral("Поиск задач..."));
        edit->setClearButtonEnabled(true);
        connect(edit, &QLineEdit::textChanged, this, &TaskComboBox::onFilterTextChanged);
        edit->installEventFilter(this);
        m_filterEdit = edit;
        auto *empty = new QLabel(QStringLiteral("Ничего не найдено"));
        empty->setAlignment(Qt::AlignCenter);
        empty->setEnabled(false);
        empty->setVisible(false);
        m_filterEmpty = empty;
    }
    QWidget *container = m_tree->parentWidget();
    if (!container)
        return;
    auto *layout = qobject_cast<QBoxLayout *>(container->layout());
    if (!layout)
        return;
    // Встраивается один раз: повторное открытие не дублирует виджеты.
    if (m_filterEdit->parentWidget() != container) {
        layout->insertWidget(0, m_filterEdit);
        layout->insertWidget(1, m_filterEmpty);
        const QSignalBlocker blocker(m_filterEdit);
        m_filterEdit->setText(m_filter->query());
    }
    updateEmptyState();
}

void TaskComboBox::showPopup()
{
    QComboBox::showPopup();
    enlargePopup();
    ensureFilterWidgets();
    if (m_filterEdit)
        m_filterEdit->setFocus();
}

void TaskComboBox::enlargePopup()
{
    QWidget *popup = m_tree->parentWidget();
    if (!popup)
        return;
    QRect geometry = popup->geometry();
    const QScreen *targetScreen = screen();
    const QRect available = targetScreen ? targetScreen->availableGeometry() : QRect();
    // Список над полем растёт вверх от своей нижней границы, под полем - вниз; до края экрана.
    const bool above = geometry.bottom() <= mapToGlobal(QPoint(0, 0)).y() + 1;
    int height = int(geometry.height() * PopupHeightFactor);
    if (!available.isEmpty()) {
        const int room = above ? geometry.bottom() - available.top() + 1 : available.bottom() - geometry.top() + 1;
        height = qMin(height, room);
    }
    if (height <= geometry.height())
        return;
    if (above)
        geometry.setTop(geometry.bottom() - height + 1);
    else
        geometry.setHeight(height);
    popup->setGeometry(geometry);
}

void TaskComboBox::hidePopup()
{
    QComboBox::hidePopup();
    // Фокус обратно на комбобокс: колесо и клавиатура работают как раньше.
    setFocus();
}

QModelIndex TaskComboBox::firstTaskProxy(const QModelIndex &parent) const
{
    for (int row = 0; row < m_filter->rowCount(parent); ++row) {
        const QModelIndex idx = m_filter->index(row, 0, parent);
        if (hasTask(idx))
            return idx;
        if (m_filter->hasChildren(idx)) {
            const QModelIndex found = firstTaskProxy(idx);
            if (found.isValid())
                return found;
        }
    }
    return {};
}

void TaskComboBox::selectFirstVisible()
{
    const QModelIndex index = firstTaskProxy();
    if (index.isValid()) {
        hidePopup();
        selectTaskAt(index);
    }
}

void TaskComboBox::selectTaskAt(const QModelIndex &proxyIndex)
{
    if (!proxyIndex.isValid() || !hasTask(proxyIndex))
        return;
    const QJsonObject task = taskData(proxyIndex);
    m_pathEdit->setPathSegments(pathSegments(m_filter->mapToSource(proxyIndex)));
    m_selected = task;
    emit taskSelected(task);
}

void TaskComboBox::loadTasks(const QJsonArray &data)
{
    const QString previous = selectedTaskIid();
    m_model->loadData(data);
    if (!m_sizedWithTasks && m_filter->rowCount() > 0) {
        // QComboBox считает высоту с учётом иконок пунктов при первом показе
        // (AdjustToContentsOnFirstShow), а задачи приходят из ядра позже: размер
        // пересчитывается при первой загрузке.
        m_sizedWithTasks = true;
        setSizeAdjustPolicy(QComboBox::AdjustToContents);
        setSizeAdjustPolicy(QComboBox::AdjustToContentsOnFirstShow);
        updateGeometry();
    }
    updateEmptyState();
    if (!m_filter->query().isEmpty())
        m_tree->expandAll();  // фильтр пережил перезагрузку: совпадения раскрыты
    if (!previous.isEmpty()) {
        const QModelIndex source = m_model->findTaskByIid(previous);
        if (source.isValid()) {
            const QJsonObject task = taskData(source);
            m_pathEdit->setPathSegments(pathSegments(source));
            m_selected = task;
            // Текущий индекс - только если задача видна через фильтр.
            const QModelIndex proxy = m_filter->mapFromSource(source);
            if (proxy.isValid()) {
                m_tree->setCurrentIndex(proxy);
                for (QModelIndex parent = proxy.parent(); parent.isValid(); parent = parent.parent())
                    m_tree->expand(parent);
            }
            emit taskSelected(task);
            return;
        }
    }
    m_selected.reset();
}

void TaskComboBox::expandAllItems(const QModelIndex &index)
{
    if (!index.isValid()) {
        for (int row = 0; row < m_filter->rowCount(); ++row)
            expandAllItems(m_filter->index(row, 0));
        return;
    }
    if (m_filter->hasChildren(index)) {
        m_tree->expand(index);
        for (int row = 0; row < m_filter->rowCount(index); ++row)
            expandAllItems(m_filter->index(row, 0, index));
    }
}

void TaskComboBox::selectFirstTask()
{
    const QModelIndex first = firstTaskProxy();
    QJsonObject task;
    if (first.isValid()) {
        m_tree->setCurrentIndex(first);
        task = taskData(first);
        m_pathEdit->setPathSegments(pathSegments(m_filter->mapToSource(first)));
        m_selected = task;
    } else {
        m_pathEdit->clearSegments();
        m_selected.reset();
    }
    emit taskSelected(task);
}

QString TaskComboBox::selectedTaskIid() const
{
    return m_selected ? m_selected->value(QStringLiteral("iid")).toString() : QString();
}

void TaskComboBox::refreshIcons()
{
    m_model->refreshIcons();
    if (m_selected) {
        const QModelIndex source = m_model->findTaskByIid(selectedTaskIid());
        if (source.isValid())
            m_pathEdit->setPathSegments(pathSegments(source));
    }
}

QList<TaskPathLineEdit::Segment> TaskComboBox::pathSegments(QModelIndex index) const
{
    QList<TaskPathLineEdit::Segment> segments;
    for (; index.isValid(); index = index.parent()) {
        const QStandardItem *item = m_model->itemFromIndex(index);
        if (item)
            segments.prepend({item->icon(), item->text()});
    }
    return segments;
}

} // namespace dno
