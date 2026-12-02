#include "ui/commands/commandeditor.h"

#include "core/coreconnection.h"
#include "ui/commands/ansibleimport.h"
#include "ui/commands/commandeditdialogs.h"
#include "ui/commands/commandimport.h"
#include "ui/common/icons.h"
#include "ui/common/importwarnings.h"
#include "ui/common/naturalsort.h"
#include "ui/commands/scripteditor.h"
#include "ui/commands/shellhighlight.h"

#include <QAbstractTextDocumentLayout>
#include <QApplication>
#include <QCheckBox>
#include <QDropEvent>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QHelpEvent>
#include <QInputDialog>
#include <QJsonDocument>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QPainter>
#include <QPushButton>
#include <QSpinBox>
#include <QSplitter>
#include <QTableWidget>
#include <QTextDocument>
#include <QToolButton>
#include <QToolTip>
#include <QUuid>
#include <QVBoxLayout>

#include <algorithm>
#include <list>

namespace dno {

namespace {

// Плоские кнопки-значки над деревом задач.
const char *FlatToolButtonQss =
    "QToolButton { padding: 0; margin: 0; border: 1px solid transparent; "
    "border-radius: 4px; background: transparent; }"
    "QToolButton:hover { background: palette(midlight); border: 1px solid palette(mid); }"
    "QToolButton:pressed { background: palette(midlight); border: 1px solid palette(highlight); }"
    "QToolButton:checked { background: palette(midlight); border: 1px solid palette(highlight); }"
    "QToolButton:disabled { background: transparent; border: 1px solid transparent; }";

QString newIid()
{
    return QUuid::createUuid().toString(QUuid::Id128);
}

bool isTask(const QJsonObject &item)
{
    return item.contains(QStringLiteral("name")) && item.contains(QStringLiteral("commands"));
}

// SSH-шаг выполняется в окружении пользователя рабочего стола.
bool desktopSessionForStep(const QJsonObject &step)
{
    if (step.value(QStringLiteral("type")).toString(QStringLiteral("ssh")) != QLatin1String("ssh"))
        return false;
    return step.value(QStringLiteral("desktop_session")).toBool(false);
}

struct StepType {
    QString label;
    QString icon;
    QString tooltip;
};

StepType stepType(const QString &kind)
{
    if (kind == QLatin1String("ssh"))
        return {QStringLiteral("SSH"), QStringLiteral("command_ssh"), QStringLiteral("Команда на удалённом хосте через SSH")};
    if (kind == QLatin1String("sftp"))
        return {QStringLiteral("SFTP"), QStringLiteral("command_sftp"), QStringLiteral("Передача файлов через SFTP")};
    if (kind == QLatin1String("local"))
        return {QStringLiteral("Локально"), QStringLiteral("command_local"), QStringLiteral("Команда на компьютере оператора")};
    return {kind, QStringLiteral("command"), kind};
}

QToolButton *flatButton(const QString &iconKey, const QString &tip)
{
    auto *button = new QToolButton;
    button->setIcon(icons::icon(iconKey));
    button->setProperty("dnoIconKey", iconKey);
    button->setToolTip(tip);
    button->setAutoRaise(false);
    button->setToolButtonStyle(Qt::ToolButtonIconOnly);
    button->setIconSize(QSize(32, 32));
    button->setFixedSize(QSize(32, 32));
    button->setStyleSheet(QLatin1String(FlatToolButtonQss));
    return button;
}

} // namespace

QJsonObject moveDesktopSessionToSteps(QJsonObject task)
{
    if (!task.contains(QStringLiteral("desktop_session")))
        return task;
    const bool fallback = task.value(QStringLiteral("desktop_session")).toBool(false);
    QJsonArray steps;
    for (const QJsonValue &value : task.value(QStringLiteral("commands")).toArray()) {
        QJsonObject step = value.isString() ? QJsonObject{{QStringLiteral("type"), QStringLiteral("ssh")},
                                                          {QStringLiteral("text"), value.toString()}}
                                            : value.toObject();
        if (value.isObject() || value.isString()) {
            if (step.value(QStringLiteral("type")).toString(QStringLiteral("ssh")) == QLatin1String("ssh") &&
                !step.contains(QStringLiteral("desktop_session")))
                step.insert(QStringLiteral("desktop_session"), fallback);
            steps.append(step);
        } else {
            steps.append(value);
        }
    }
    task.insert(QStringLiteral("commands"), steps);
    task.remove(QStringLiteral("desktop_session"));
    return task;
}

// --- TaskEditModel ---------------------------------------------------------------------------

TaskEditModel::TaskEditModel(int defaultTimeout, QObject *parent) : QStandardItemModel(parent), m_defaultTimeout(defaultTimeout)
{
    setHorizontalHeaderLabels({QStringLiteral("Элемент")});
}

QJsonObject TaskEditModel::defaultTask() const
{
    return QJsonObject{{QStringLiteral("name"), QStringLiteral("Новая задача")},
                       {QStringLiteral("description"), QString()},
                       {QStringLiteral("commands"), QJsonArray{QJsonObject{{QStringLiteral("type"), QStringLiteral("ssh")},
                                                                           {QStringLiteral("text"), QString()}}}},
                       {QStringLiteral("timeout"), m_defaultTimeout},
                       {QStringLiteral("params"), QJsonArray()}};
}

void TaskEditModel::loadData(const QJsonArray &data)
{
    clear();
    populate(invisibleRootItem(), data);
}

void TaskEditModel::populate(QStandardItem *parent, const QJsonArray &data)
{
    for (const QJsonValue &value : data) {
        if (!value.isObject())
            continue;
        QJsonObject item = value.toObject();
        if (isTask(item)) {
            item = moveDesktopSessionToSteps(item);
            const QJsonArray commands = item.value(QStringLiteral("commands")).toArray();
            if (!commands.isEmpty() && !commands.first().isObject()) {
                QJsonArray converted;
                for (const QJsonValue &cmd : commands)
                    converted.append(QJsonObject{{QStringLiteral("type"), QStringLiteral("ssh")}, {QStringLiteral("text"), cmd.toString()}});
                item.insert(QStringLiteral("commands"), converted);
            }
            auto *task = new QStandardItem(item.value(QStringLiteral("name")).toString(QStringLiteral("Без имени")));
            task->setEditable(false);
            task->setSelectable(true);
            task->setIcon(icons::icon(QStringLiteral("command")));
            task->setData(item, DataRole);
            parent->appendRow(task);
        } else if (item.size() == 1 && item.begin().value().isArray()) {
            auto *category = new QStandardItem(item.keys().first());
            category->setEditable(false);
            category->setSelectable(true);
            category->setIcon(icons::icon(QStringLiteral("folder")));
            parent->appendRow(category);
            populate(category, item.begin().value().toArray());
        }
    }
}

std::optional<QJsonObject> TaskEditModel::taskData(const QModelIndex &index) const
{
    if (!index.isValid())
        return std::nullopt;
    const QVariant value = data(index, DataRole);
    if (!value.isValid())
        return std::nullopt;
    return value.toJsonObject();
}

bool TaskEditModel::isCategory(const QModelIndex &index) const
{
    return index.isValid() && !taskData(index);
}

bool TaskEditModel::addItem(const QModelIndex &parentIndex, QJsonObject data, bool category)
{
    if (!category)
        data = moveDesktopSessionToSteps(data);
    QStandardItem *parent = parentIndex.isValid() ? itemFromIndex(parentIndex) : invisibleRootItem();
    if (!parent)
        return false;
    QStandardItem *item = nullptr;
    if (category) {
        item = new QStandardItem(data.keys().value(0));
        item->setIcon(icons::icon(QStringLiteral("folder")));
    } else {
        item = new QStandardItem(data.value(QStringLiteral("name")).toString(QStringLiteral("Без имени")));
        item->setIcon(icons::icon(QStringLiteral("command")));
        // Новой задаче - свой iid.
        if (data.value(QStringLiteral("iid")).toString().isEmpty())
            data.insert(QStringLiteral("iid"), newIid());
        item->setData(data, DataRole);
    }
    item->setEditable(false);
    item->setSelectable(true);
    parent->appendRow(item);
    emit structureChanged();
    return true;
}

bool TaskEditModel::removeItem(const QModelIndex &index)
{
    if (!index.isValid())
        return false;
    const bool removed = removeRow(index.row(), index.parent());
    if (removed)
        emit structureChanged();
    return removed;
}

bool TaskEditModel::updateItem(const QModelIndex &index, QJsonObject data)
{
    if (data.contains(QStringLiteral("commands")))
        data = moveDesktopSessionToSteps(data);
    if (!index.isValid())
        return false;
    QStandardItem *item = itemFromIndex(index);
    if (!item)
        return false;
    if (isCategory(index)) {
        item->setText(data.keys().value(0));
    } else {
        // iid прежней задачи сохраняется, если в новых данных его нет.
        const QString existing = taskData(index)->value(QStringLiteral("iid")).toString();
        if (!existing.isEmpty() && !data.contains(QStringLiteral("iid")))
            data.insert(QStringLiteral("iid"), existing);
        else if (data.value(QStringLiteral("iid")).toString().isEmpty())
            data.insert(QStringLiteral("iid"), newIid());
        if (data.contains(QStringLiteral("commands"))) {
            QJsonArray steps;
            for (const QJsonValue &cmd : data.value(QStringLiteral("commands")).toArray())
                steps.append(cmd.isString() ? QJsonValue(QJsonObject{{QStringLiteral("type"), QStringLiteral("ssh")},
                                                                     {QStringLiteral("text"), cmd.toString()}})
                                            : cmd);
            data.insert(QStringLiteral("commands"), steps);
        }
        item->setText(data.value(QStringLiteral("name")).toString(QStringLiteral("Без имени")));
        item->setData(data, DataRole);
    }
    emit structureChanged();
    return true;
}

QJsonArray TaskEditModel::dataStructure(const QModelIndex &parentIndex) const
{
    QJsonArray out;
    for (int row = 0; row < rowCount(parentIndex); ++row) {
        const QModelIndex idx = index(row, 0, parentIndex);
        if (const std::optional<QJsonObject> task = taskData(idx)) {
            out.append(*task);
        } else if (const QStandardItem *item = itemFromIndex(idx)) {
            out.append(QJsonObject{{item->text(), dataStructure(idx)}});
        }
    }
    return out;
}

void TaskEditModel::refreshIcons()
{
    // Иконка по типу элемента: категория - folder, задача - command.
    std::function<void(QStandardItem *)> walk = [&](QStandardItem *parent) {
        for (int row = 0; row < parent->rowCount(); ++row) {
            QStandardItem *child = parent->child(row);
            if (!child)
                continue;
            child->setIcon(icons::icon(child->data(DataRole).isValid() ? QStringLiteral("command") : QStringLiteral("folder")));
            if (child->rowCount())
                walk(child);
        }
    };
    walk(invisibleRootItem());
}

bool TaskEditModel::dropMimeData(const QMimeData *data, Qt::DropAction action, int row, int column, const QModelIndex &parent)
{
    // Иконки темы с векторным движком перенос через QDataStream не переживают:
    // после броска они восстанавливаются по типу элемента.
    const bool ok = QStandardItemModel::dropMimeData(data, action, row, column, parent);
    if (ok)
        refreshIcons();
    return ok;
}

// --- EditorTreeView --------------------------------------------------------------------------

EditorTreeView::EditorTreeView(QWidget *parent) : QTreeView(parent)
{
    setDragEnabled(true);
    setAcceptDrops(true);
    setDragDropMode(QAbstractItemView::InternalMove);
    setDropIndicatorShown(true);
}

void EditorTreeView::dropEvent(QDropEvent *event)
{
    const QModelIndex dropIndex = indexAt(event->position().toPoint());
    const QModelIndex target = dropIndicatorPosition() == QAbstractItemView::OnItem ? dropIndex : dropIndex.parent();
    auto *editModel = qobject_cast<TaskEditModel *>(model());
    if (target.isValid() && editModel && !editModel->isCategory(target)) {
        event->ignore();
        return;
    }
    QTreeView::dropEvent(event);
    emit dataChangedByDrop();
}

void EditorTreeView::mousePressEvent(QMouseEvent *event)
{
    // Щелчок по пустому месту снимает выделение: новые элементы уходят в корень.
    if (event->button() == Qt::LeftButton && !indexAt(event->position().toPoint()).isValid()) {
        clearSelection();
        setCurrentIndex(QModelIndex());
    }
    QTreeView::mousePressEvent(event);
}

// --- Делегаты таблицы шагов ------------------------------------------------------------------

QSize CommandTypeDelegate::sizeHint(const QStyleOptionViewItem &, const QModelIndex &) const
{
    return {IconSize + 16, IconSize + 14};
}

QIcon CommandTypeDelegate::displayIcon(const QIcon &icon, const QStyleOptionViewItem &option, const QSize &size)
{
    // На выделении - цвет текста выделения, в выключенной таблице - неактивный цвет.
    QColor color;
    if (!(option.state & QStyle::State_Enabled))
        color = option.palette.color(QPalette::Disabled, QPalette::Text);
    else if (option.state & QStyle::State_Selected)
        color = option.palette.color(QPalette::HighlightedText);
    else
        return icon;
    const qreal ratio = option.widget ? option.widget->devicePixelRatioF() : 1.0;
    QPixmap pixmap = icon.pixmap(size, ratio);
    if (pixmap.isNull())
        return icon;
    QPainter painter(&pixmap);
    painter.setCompositionMode(QPainter::CompositionMode_SourceIn);
    painter.fillRect(pixmap.rect(), color);
    painter.end();
    return QIcon(pixmap);
}

void CommandTypeDelegate::paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const
{
    QStyleOptionViewItem opt(option);
    initStyleOption(&opt, index);
    const QIcon icon = displayIcon(opt.icon, opt, QSize(IconSize, IconSize));
    opt.icon = QIcon();
    opt.text.clear();
    opt.features &= ~QStyleOptionViewItem::HasDecoration;
    QStyle *style = opt.widget ? opt.widget->style() : QApplication::style();
    style->drawControl(QStyle::CE_ItemViewItem, &opt, painter, opt.widget);
    const QRect rect(option.rect.x() + (option.rect.width() - IconSize) / 2,
                     option.rect.y() + (option.rect.height() - IconSize) / 2, IconSize, IconSize);
    painter->save();
    painter->setClipRect(option.rect);
    icon.paint(painter, rect, Qt::AlignCenter);
    painter->restore();
}

const std::vector<CommandModesDelegate::Mode> &CommandModesDelegate::modes()
{
    static const std::vector<Mode> list{
        {"desktop_session", "command_desktop_session", "В окружении пользователя рабочего стола"},
        {"background", "command_background", "Запустить и не ждать"},
    };
    return list;
}

QSize CommandModesDelegate::sizeHint(const QStyleOptionViewItem &, const QModelIndex &) const
{
    return {2 * IconSize + Gap + 16, IconSize + 14};
}

QRect CommandModesDelegate::iconRect(const QRect &cell, int position, int count)
{
    const int width = count * IconSize + (count - 1) * Gap;
    return {cell.x() + (cell.width() - width) / 2 + position * (IconSize + Gap), cell.y() + (cell.height() - IconSize) / 2,
            IconSize, IconSize};
}

void CommandModesDelegate::paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const
{
    QStyleOptionViewItem opt(option);
    initStyleOption(&opt, index);
    opt.text.clear();
    QStyle *style = opt.widget ? opt.widget->style() : QApplication::style();
    style->drawControl(QStyle::CE_ItemViewItem, &opt, painter, opt.widget);
    const QVariantMap flags = index.data(Qt::UserRole).toMap();
    std::vector<Mode> active;
    for (const Mode &mode : modes())
        if (flags.value(QLatin1String(mode.flag)).toBool())
            active.push_back(mode);
    painter->save();
    painter->setClipRect(option.rect);
    for (int i = 0; i < int(active.size()); ++i) {
        const QIcon icon = displayIcon(icons::icon(QLatin1String(active[i].icon)), opt, QSize(IconSize, IconSize));
        icon.paint(painter, iconRect(option.rect, i, int(active.size())), Qt::AlignCenter);
    }
    painter->restore();
}

bool CommandModesDelegate::helpEvent(QHelpEvent *event, QAbstractItemView *view, const QStyleOptionViewItem &option,
                                     const QModelIndex &index)
{
    // Подсказка - о том режиме, на который указывает мышь.
    if (event->type() == QEvent::ToolTip) {
        const QVariantMap flags = index.data(Qt::UserRole).toMap();
        std::vector<Mode> active;
        for (const Mode &mode : modes())
            if (flags.value(QLatin1String(mode.flag)).toBool())
                active.push_back(mode);
        for (int i = 0; i < int(active.size()); ++i) {
            if (iconRect(option.rect, i, int(active.size())).contains(event->pos())) {
                QToolTip::showText(event->globalPos(), QString::fromUtf8(active[i].label), view->viewport(), option.rect);
                return true;
            }
        }
    }
    return CommandTypeDelegate::helpEvent(event, view, option, index);
}

QSize CommandPreviewDelegate::sizeHint(const QStyleOptionViewItem &option, const QModelIndex &index) const
{
    const int lines = qMin(MaxLines, int(index.data().toString().count(QLatin1Char('\n'))) + 1);
    return {160, lines * option.fontMetrics.lineSpacing() + 14};
}

void CommandPreviewDelegate::paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const
{
    QStyleOptionViewItem opt(option);
    initStyleOption(&opt, index);
    // Не больше трёх строк по 500 символов: разметка больших шагов ограничена.
    const QString text = index.data(Qt::DisplayRole).toString();
    const QStringList lines = text.split(QLatin1Char('\n'));
    QStringList shown;
    for (int i = 0; i < qMin(MaxLines, int(lines.size())); ++i)
        shown.append(lines.at(i).size() > 500 ? lines.at(i).left(500) + QStringLiteral(" …") : lines.at(i));
    QString preview = shown.join(QLatin1Char('\n'));
    if (lines.size() > MaxLines)
        preview += QStringLiteral(" …");
    // Тип шага - строка в данных столбца 0, иначе его текст (у окна импорта Ansible в данных
    // сведения строки, тип - в тексте).
    const QModelIndex typeIndex = index.siblingAtColumn(0);
    const QVariant typeData = typeIndex.data(Qt::UserRole);
    QString type = typeData.typeId() == QMetaType::QString ? typeData.toString() : QString();
    if (type.isEmpty())
        type = typeIndex.data().toString().toLower();

    QTextDocument doc;
    doc.setDocumentMargin(0);
    doc.setDefaultFont(opt.font);
    QTextOption textOption;
    textOption.setWrapMode(QTextOption::NoWrap);
    doc.setDefaultTextOption(textOption);
    doc.setPlainText(preview);
    std::unique_ptr<BashSyntaxHighlighter> highlighter;
    if (type == QLatin1String("ssh")) {
        highlighter = std::make_unique<BashSyntaxHighlighter>(&doc);
        highlighter->refreshTheme(opt.palette);
    }
    opt.text.clear();
    QStyle *style = opt.widget ? opt.widget->style() : QApplication::style();
    style->drawControl(QStyle::CE_ItemViewItem, &opt, painter, opt.widget);
    const QRect rect = option.rect.adjusted(7, 7, -7, -7);
    QAbstractTextDocumentLayout::PaintContext context;
    context.palette = opt.palette;
    if (opt.state & QStyle::State_Selected) {
        QAbstractTextDocumentLayout::Selection selection;
        selection.cursor = QTextCursor(&doc);
        selection.cursor.select(QTextCursor::Document);
        selection.format.setForeground(opt.palette.color(QPalette::HighlightedText));
        context.selections.append(selection);
    }
    painter->save();
    painter->setClipRect(rect);
    // Текст по центру высоты ячейки, как значки типа и режимов.
    const qreal offset = qMax(0.0, (rect.height() - doc.size().height()) / 2);
    painter->translate(rect.left(), rect.top() + offset);
    doc.documentLayout()->draw(painter, context);
    painter->restore();
}

// --- CommandEditorDialog ---------------------------------------------------------------------

CommandEditorDialog::CommandEditorDialog(CoreConnection *connection, const QJsonArray &tasks, int defaultTimeout,
                                         bool expand, QWidget *parent)
    : QDialog(parent), m_connection(connection), m_defaultTimeout(defaultTimeout), m_expand(expand)
{
    setSizeGripEnabled(true);
    setWindowTitle(QStringLiteral("Редактор команд"));
    setMinimumSize(480, 480);
    resize(825, 540);
    m_model = new TaskEditModel(defaultTimeout, this);
    m_model->loadData(tasks);

    // Дерево задач.
    m_tree = new EditorTreeView;
    m_tree->setModel(m_model);
    m_tree->setHeaderHidden(true);
    m_tree->header()->setSectionResizeMode(0, QHeaderView::Stretch);
    m_tree->setContentsMargins(4, 4, 4, 4);
    connect(m_tree, &EditorTreeView::dataChangedByDrop, this, [this] { m_modified = true; });

    auto *treeToolbar = new QHBoxLayout;
    treeToolbar->setContentsMargins(0, 4, 0, 0);
    treeToolbar->setSpacing(2);
    m_addFolder = flatButton(QStringLiteral("menu_add_folder"), QStringLiteral("Добавить категорию (папку). Ctrl+клик - в корень дерева"));
    m_addCommand = flatButton(QStringLiteral("menu_add_command"), QStringLiteral("Добавить новую команду. Ctrl+клик - в корень дерева"));
    m_sort = flatButton(QStringLiteral("menu_sort"), QStringLiteral("Сортировать по алфавиту: выбранную папку или всё дерево"));
    m_deleteItem = flatButton(QStringLiteral("menu_delete"), QStringLiteral("Удалить выбранный элемент (папку или команду)"));
    m_deleteItem->setEnabled(false);
    m_expandAll = flatButton(QStringLiteral("toolbar_expand_all"), QStringLiteral("Развернуть всё дерево"));
    m_collapseAll = flatButton(QStringLiteral("toolbar_collapse_all"), QStringLiteral("Свернуть всё дерево"));
    m_importServer = flatButton(QStringLiteral("menu_download"), QStringLiteral("Импортировать задачи с сервера…"));
    m_importServer->setAccessibleName(QStringLiteral("Импортировать задачи с сервера"));
    treeToolbar->addWidget(m_addFolder);
    treeToolbar->addWidget(m_addCommand);
    treeToolbar->addWidget(m_sort);
    treeToolbar->addWidget(m_importServer);
    treeToolbar->addStretch(1);
    treeToolbar->addWidget(m_expandAll);
    treeToolbar->addWidget(m_collapseAll);
    treeToolbar->addWidget(m_deleteItem);
    m_filter = new QLineEdit;
    m_filter->setPlaceholderText(QStringLiteral("Поиск команд..."));
    m_filter->setClearButtonEnabled(true);
    m_filter->setToolTip(QStringLiteral("Фильтр по имени команды или пути (Папка → Команда)"));
    auto *treeContainer = new QVBoxLayout;
    treeContainer->addLayout(treeToolbar);
    treeContainer->addWidget(m_filter);
    treeContainer->addWidget(m_tree);
    treeContainer->setContentsMargins(0, 0, 0, 0);
    treeContainer->setSpacing(4);
    m_tree->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_tree, &QWidget::customContextMenuRequested, this, &CommandEditorDialog::showTreeContextMenu);

    // Форма элемента.
    auto *leftPanel = new QWidget;
    auto *leftLayout = new QVBoxLayout(leftPanel);
    leftLayout->setContentsMargins(4, 0, 4, 4);
    leftLayout->setSpacing(8);
    m_editorFrame = new QGroupBox(QStringLiteral("Редактирование элемента"));
    auto *frameLayout = new QVBoxLayout;
    frameLayout->setContentsMargins(8, 8, 8, 8);
    frameLayout->setSpacing(8);
    m_editorFrame->setLayout(frameLayout);
    auto *nameLabel = new QLabel(QStringLiteral("Имя:"));
    m_nameEdit = new QLineEdit;
    m_nameEdit->setPlaceholderText(QStringLiteral("Введите значение..."));
    auto *descLabel = new QLabel(QStringLiteral("Описание:"));
    m_descEdit = new QLineEdit;
    m_descEdit->setPlaceholderText(QStringLiteral("Введите значение..."));
    auto *timeoutLabel = new QLabel(QStringLiteral("Таймаут (сек):"));
    m_timeout = new QSpinBox;
    m_timeout->setRange(0, 7200);
    m_timeout->setValue(defaultTimeout);
    m_timeout->setSuffix(QStringLiteral(" сек"));
    auto *paramsLayout = new QHBoxLayout;
    paramsLayout->setContentsMargins(4, 4, 4, 4);
    m_paramsLabel = new QLabel(QStringLiteral("Параметры:"));
    m_paramsButton = new QPushButton(QStringLiteral("Редактировать..."));
    connect(m_paramsButton, &QPushButton::clicked, this, &CommandEditorDialog::editParams);
    m_paramsButton->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    paramsLayout->addWidget(m_paramsLabel);
    paramsLayout->addStretch(1);
    paramsLayout->addWidget(m_paramsButton);
    auto *commandsLabel = new QLabel(QStringLiteral("Команды для выполнения:"));

    m_commands = new QTableWidget;
    m_commands->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_commands->setItemDelegateForColumn(0, new CommandTypeDelegate(m_commands));
    m_commands->setItemDelegateForColumn(1, new CommandPreviewDelegate(m_commands));
    m_commands->setItemDelegateForColumn(2, new CommandModesDelegate(m_commands));
    m_commands->verticalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
    m_commands->setColumnCount(3);
    m_commands->setHorizontalHeaderLabels({QStringLiteral("Тип"), QStringLiteral("Команда"), QStringLiteral("Режим")});
    m_commands->setIconSize(QSize(24, 24));
    m_commands->horizontalHeader()->setDefaultAlignment(Qt::AlignCenter);
    m_commands->horizontalHeaderItem(0)->setTextAlignment(Qt::AlignCenter);
    m_commands->setToolTip(QStringLiteral("Первые три строки каждого шага. Двойной клик или F2 - редактировать, Del - удалить"));
    m_commands->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Fixed);
    m_commands->setColumnWidth(0, 48);
    m_commands->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
    m_commands->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Fixed);
    m_commands->setColumnWidth(2, 76);
    m_commands->horizontalHeaderItem(2)->setToolTip(QStringLiteral(
        "Окружение пользователя рабочего стола и запуск без ожидания. Режимы независимы и могут быть включены вместе."));
    m_commands->verticalHeader()->setVisible(false);
    m_commands->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_commands->setSelectionMode(QAbstractItemView::SingleSelection);
    // Шаги - моноширинным, как в импорте Ansible и редакторе Bash.
    m_commands->setFont(scriptFont());
    m_commands->installEventFilter(this);

    auto *stepButtons = new QHBoxLayout;
    m_addSsh = new QPushButton(QStringLiteral("Добавить SSH-команду"));
    m_addSftp = new QPushButton(QStringLiteral("Добавить SFTP-команду"));
    m_addLocal = new QPushButton(QStringLiteral("Добавить локальную команду"));
    for (const auto &[button, key] : {std::pair{m_addSsh, "command_ssh"}, std::pair{m_addSftp, "command_sftp"},
                                      std::pair{m_addLocal, "command_local"}}) {
        button->setIcon(icons::icon(QLatin1String(key)));
        button->setProperty("dnoIconKey", QLatin1String(key));
    }
    m_removeStep = new QPushButton(QStringLiteral("Удалить команду"));
    m_removeStep->setIcon(icons::icon(QStringLiteral("menu_delete")));
    m_removeStep->setProperty("dnoIconKey", QStringLiteral("menu_delete"));
    stepButtons->addWidget(m_addSsh, 1);
    stepButtons->addWidget(m_addSftp, 1, Qt::AlignCenter);
    stepButtons->addWidget(m_addLocal, 1, Qt::AlignRight);
    stepButtons->addStretch();
    auto *ioButtons = new QHBoxLayout;
    m_importButton = new QPushButton(QStringLiteral("Импорт команд"));
    m_exportButton = new QPushButton(QStringLiteral("Экспорт команд"));
    m_ansibleButton = new QPushButton(QStringLiteral("Импорт Ansible"));
    ioButtons->addWidget(m_importButton);
    ioButtons->addWidget(m_exportButton);
    ioButtons->addWidget(m_ansibleButton);
    ioButtons->addStretch();
    ioButtons->setStretch(0, 1);
    ioButtons->setStretch(1, 1);
    ioButtons->setStretch(2, 1);

    frameLayout->addWidget(nameLabel);
    frameLayout->addWidget(m_nameEdit);
    frameLayout->addWidget(descLabel);
    frameLayout->addWidget(m_descEdit);
    frameLayout->addWidget(timeoutLabel);
    frameLayout->addWidget(m_timeout);
    m_session = new QCheckBox(QStringLiteral("Одна SSH-сессия на задачу"));
    m_session->setToolTip(QStringLiteral("Выполнять все ssh-шаги задачи в общем persistent shell: переменные register/set_fact "
                                         "живут между шагами. На нодах без session-поддержки - отказ с просьбой обновить ноду."));
    frameLayout->addWidget(m_session);
    frameLayout->addLayout(paramsLayout);
    frameLayout->addWidget(commandsLabel);
    frameLayout->addWidget(m_commands, 1);
    frameLayout->addLayout(stepButtons, 0);
    frameLayout->addWidget(m_removeStep, 0, Qt::AlignCenter);
    frameLayout->addLayout(ioButtons);
    frameLayout->addStretch();
    leftLayout->addWidget(m_editorFrame);
    leftLayout->setStretchFactor(m_editorFrame, 1);

    m_splitter = new QSplitter(Qt::Horizontal);
    m_splitter->setHandleWidth(4);
    auto *treeWidget = new QWidget;
    treeWidget->setLayout(treeContainer);
    m_splitter->addWidget(treeWidget);
    m_splitter->addWidget(leftPanel);
    m_splitter->setSizes({300, 500});

    auto *dialogButtons = new QHBoxLayout;
    dialogButtons->setContentsMargins(0, 8, 0, 0);
    dialogButtons->setSpacing(8);
    dialogButtons->setAlignment(Qt::AlignRight);
    m_okButton = new QPushButton(QStringLiteral("Ok"));
    m_cancelButton = new QPushButton(QStringLiteral("Отмена"));
    m_applyButton = new QPushButton(QStringLiteral("Применить"));
    for (QPushButton *button : {m_okButton, m_applyButton, m_cancelButton})
        dialogButtons->addWidget(button);
    connect(m_okButton, &QPushButton::clicked, this, [this] {
        // При ошибке сохранения окно остаётся открытым с несохранёнными правками.
        applyChanges([this](bool ok) {
            if (ok)
                accept();
        });
    });
    connect(m_cancelButton, &QPushButton::clicked, this, &CommandEditorDialog::reject);
    connect(m_applyButton, &QPushButton::clicked, this, [this] { applyChanges(); });

    auto *mainLayout = new QVBoxLayout(this);
    mainLayout->setContentsMargins(8, 8, 8, 8);
    mainLayout->setSpacing(8);
    mainLayout->addWidget(m_splitter);
    mainLayout->addLayout(dialogButtons);

    // Каждая правка поля сразу попадает в модель.
    connect(m_nameEdit, &QLineEdit::textEdited, this, [this](const QString &text) { commitField(QStringLiteral("name"), text); });
    connect(m_nameEdit, &QLineEdit::editingFinished, this, &CommandEditorDialog::restoreEmptyName);
    connect(m_descEdit, &QLineEdit::textEdited, this,
            [this](const QString &text) { commitField(QStringLiteral("description"), text); });
    connect(m_timeout, &QSpinBox::valueChanged, this, [this](int value) { commitField(QStringLiteral("timeout"), value); });
    connect(m_session, &QCheckBox::toggled, this, [this](bool checked) { commitField(QStringLiteral("session"), checked); });
    connect(m_tree->selectionModel(), &QItemSelectionModel::currentChanged, this, &CommandEditorDialog::onSelectionChanged);
    connect(m_addSsh, &QPushButton::clicked, this, [this] { addStepOfType(QStringLiteral("ssh")); });
    connect(m_addSftp, &QPushButton::clicked, this, [this] { addStepOfType(QStringLiteral("sftp")); });
    connect(m_addLocal, &QPushButton::clicked, this, [this] { addStepOfType(QStringLiteral("local")); });
    connect(m_removeStep, &QPushButton::clicked, this, &CommandEditorDialog::deleteSelectedStep);
    connect(m_importButton, &QPushButton::clicked, this, &CommandEditorDialog::importCommands);
    connect(m_exportButton, &QPushButton::clicked, this, &CommandEditorDialog::exportCommands);
    connect(m_ansibleButton, &QPushButton::clicked, this, &CommandEditorDialog::importAnsible);
    auto ctrlHeld = [] { return bool(QApplication::keyboardModifiers() & Qt::ControlModifier); };
    connect(m_addFolder, &QToolButton::clicked, this, [this, ctrlHeld] { addCategory(ctrlHeld()); });
    connect(m_addCommand, &QToolButton::clicked, this, [this, ctrlHeld] { addCommand(ctrlHeld()); });
    connect(m_sort, &QToolButton::clicked, this, [this] { sortTree(); });
    connect(m_importServer, &QToolButton::clicked, this, &CommandEditorDialog::importFromServer);
    connect(m_deleteItem, &QToolButton::clicked, this, &CommandEditorDialog::deleteItem);
    connect(m_expandAll, &QToolButton::clicked, m_tree, &QTreeView::expandAll);
    connect(m_collapseAll, &QToolButton::clicked, m_tree, &QTreeView::collapseAll);
    connect(m_filter, &QLineEdit::textChanged, this, [this] { applyTreeFilter(); });
    connect(m_model, &TaskEditModel::structureChanged, this, [this] { applyTreeFilter(); });
    connect(m_commands, &QTableWidget::itemDoubleClicked, this, [this](QTableWidgetItem *item) { editStep(item->row()); });

    // Enter в полях не нажимает кнопки окна: кнопки по умолчанию нет ни у одной.
    for (QPushButton *button : findChildren<QPushButton *>()) {
        button->setAutoDefault(false);
        button->setDefault(false);
    }
    if (m_expand)
        m_tree->expandAll();
    m_tree->clearSelection();
    m_tree->setCurrentIndex(QModelIndex());
    onSelectionChanged(QModelIndex(), QModelIndex());
    m_modified = false;
}

bool CommandEditorDialog::eventFilter(QObject *watched, QEvent *event)
{
    // Клавиши таблицы шагов: Del - удалить, F2 и Enter - редактировать.
    if (watched == m_commands && event->type() == QEvent::KeyPress) {
        const int key = static_cast<QKeyEvent *>(event)->key();
        if (key == Qt::Key_Delete) {
            deleteSelectedStep();
            return true;
        }
        if (key == Qt::Key_F2 || key == Qt::Key_Return || key == Qt::Key_Enter) {
            editStep(m_commands->currentRow());
            return true;
        }
    }
    return QDialog::eventFilter(watched, event);
}

void CommandEditorDialog::populateCommandsTable(const QJsonArray &commands)
{
    m_commands->setRowCount(int(commands.size()));
    for (int row = 0; row < commands.size(); ++row) {
        const QJsonValue value = commands.at(row);
        const QJsonObject step = value.isObject() ? value.toObject()
                                                  : QJsonObject{{QStringLiteral("type"), QStringLiteral("ssh")},
                                                                {QStringLiteral("text"), value.toString()}};
        const QString kind = step.value(QStringLiteral("type")).toString(QStringLiteral("ssh"));
        const StepType info = stepType(kind);
        auto *typeItem = new QTableWidgetItem;
        typeItem->setData(Qt::UserRole, kind);
        typeItem->setData(Qt::AccessibleTextRole, info.label);
        typeItem->setToolTip(QStringLiteral("%1: %2").arg(info.label, info.tooltip));
        typeItem->setIcon(icons::icon(info.icon));
        m_commands->setItem(row, 0, typeItem);
        m_commands->setItem(row, 1, new QTableWidgetItem(step.value(QStringLiteral("text")).toString()));
        QVariantMap modes{{QStringLiteral("desktop_session"), desktopSessionForStep(step)},
                          {QStringLiteral("background"),
                           kind == QLatin1String("ssh") && step.value(QStringLiteral("background")).toBool(false)}};
        QStringList labels;
        for (const CommandModesDelegate::Mode &mode : CommandModesDelegate::modes())
            if (modes.value(QLatin1String(mode.flag)).toBool())
                labels.append(QString::fromUtf8(mode.label));
        auto *modeItem = new QTableWidgetItem;
        modeItem->setData(Qt::UserRole, modes);
        modeItem->setData(Qt::AccessibleTextRole,
                          labels.isEmpty() ? QStringLiteral("Обычное выполнение") : labels.join(QStringLiteral("; ")));
        modeItem->setToolTip(!labels.isEmpty() ? labels.join(QLatin1Char('\n'))
                             : kind == QLatin1String("ssh")
                                 ? QStringLiteral("SSH: настроенная учётная запись, ожидание завершения")
                                 : QStringLiteral("Режимы SSH неприменимы"));
        m_commands->setItem(row, 2, modeItem);
    }
}

void CommandEditorDialog::onSelectionChanged(const QModelIndex &current, const QModelIndex &previous)
{
    if (current == previous && current.isValid())
        return;
    updateDeleteButtonState(current);
    loadEditor(current);
}

void CommandEditorDialog::loadEditor(const QModelIndex &current)
{
    const bool category = m_model->isCategory(current);
    const QStandardItem *item = current.isValid() ? m_model->itemFromIndex(current) : nullptr;
    const std::optional<QJsonObject> data = m_model->taskData(current);
    const bool canEdit = current.isValid();
    const bool canEditDetails = canEdit && !category;
    m_editorFrame->setEnabled(canEdit);
    m_nameEdit->setEnabled(canEdit);
    for (QWidget *widget : std::initializer_list<QWidget *>{m_descEdit, m_timeout, m_session, m_commands, m_addSsh, m_addSftp,
                                                            m_addLocal, m_removeStep, m_importButton, m_exportButton,
                                                            m_paramsButton})
        widget->setEnabled(canEditDetails);
    m_loading = true;
    m_nameEdit->setText(item ? item->text() : QString());
    const QJsonObject fields = canEditDetails && data ? *data : QJsonObject();
    m_descEdit->setText(fields.value(QStringLiteral("description")).toString());
    m_timeout->setValue(fields.contains(QStringLiteral("timeout")) ? fields.value(QStringLiteral("timeout")).toInt()
                                                                  : m_defaultTimeout);
    m_session->setChecked(fields.value(QStringLiteral("session")).toBool(false));
    QStringList params;
    for (const QJsonValue &param : fields.value(QStringLiteral("params")).toArray())
        params.append(param.toString());
    m_paramsLabel->setText(QStringLiteral("Параметры: %1").arg(params.join(QStringLiteral(", "))));
    m_commands->setRowCount(0);
    populateCommandsTable(fields.value(QStringLiteral("commands")).toArray());
    m_loading = false;
}

void CommandEditorDialog::commitField(const QString &key, const QJsonValue &input)
{
    if (m_loading)
        return;
    const QModelIndex index = m_tree->currentIndex();
    if (!index.isValid())
        return;
    QJsonValue value = input;
    if (key == QLatin1String("name")) {
        value = value.toString().trimmed();
        if (value.toString().isEmpty())
            return;  // пустое имя не принимается
    }
    QJsonObject data;
    if (m_model->isCategory(index)) {
        if (key != QLatin1String("name"))
            return;
        data = QJsonObject{{value.toString(), QJsonArray()}};
    } else {
        const std::optional<QJsonObject> current = m_model->taskData(index);
        if (!current)
            return;
        data = *current;
        if (key == QLatin1String("description"))
            value = value.toString().trimmed();
        if (key == QLatin1String("session")) {
            // Ключ session пишется только при True.
            if (value.toBool())
                data.insert(QStringLiteral("session"), true);
            else
                data.remove(QStringLiteral("session"));
        } else {
            data.insert(key, value);
        }
    }
    m_committing = true;
    const bool changed = m_model->updateItem(index, data);
    m_committing = false;
    if (changed)
        setModified();
}

void CommandEditorDialog::restoreEmptyName()
{
    if (!m_nameEdit->text().trimmed().isEmpty())
        return;
    const QModelIndex index = m_tree->currentIndex();
    if (const QStandardItem *item = index.isValid() ? m_model->itemFromIndex(index) : nullptr) {
        m_loading = true;
        m_nameEdit->setText(item->text());
        m_loading = false;
    }
}

QModelIndex CommandEditorDialog::currentOrRootIndex() const
{
    const QModelIndex current = m_tree->currentIndex();
    if (!current.isValid())
        return {};
    return m_model->isCategory(current) ? current : current.parent();
}

bool CommandEditorDialog::matchFilter(const QModelIndex &index) const
{
    const QString query = m_filter->text().toCaseFolded();
    if (query.isEmpty())
        return true;
    QStringList parts;
    for (QModelIndex walk = index; walk.isValid(); walk = walk.parent())
        parts.prepend(m_model->data(walk, Qt::DisplayRole).toString());
    return parts.join(QLatin1Char(' ')).toCaseFolded().contains(query);
}

void CommandEditorDialog::applyTreeFilter()
{
    // Скрытие строк вместо прокси: индексы дерева и DnD остаются прежними.
    if (m_committing)
        return;
    if (m_filter->text().isEmpty()) {
        std::function<void(const QModelIndex &)> unhide = [&](const QModelIndex &parent) {
            for (int row = 0; row < m_model->rowCount(parent); ++row) {
                m_tree->setRowHidden(row, parent, false);
                unhide(m_model->index(row, 0, parent));
            }
        };
        unhide(QModelIndex());
        return;
    }
    std::function<bool(const QModelIndex &)> walk = [&](const QModelIndex &parent) -> bool {
        bool anyVisible = false;
        for (int row = 0; row < m_model->rowCount(parent); ++row) {
            const QModelIndex index = m_model->index(row, 0, parent);
            m_tree->setRowHidden(row, parent, false);
            m_tree->collapse(index);
            const bool childMatched = walk(index);
            const bool matched = matchFilter(index) || childMatched;
            m_tree->setRowHidden(row, parent, !matched);
            if (matched) {
                anyVisible = true;
                if (childMatched)
                    m_tree->expand(index);
            }
        }
        return anyVisible;
    };
    walk(QModelIndex());
    const QModelIndex current = m_tree->currentIndex();
    if (current.isValid() && m_tree->isRowHidden(current.row(), current.parent())) {
        m_tree->clearSelection();
        m_tree->setCurrentIndex(QModelIndex());
        onSelectionChanged(QModelIndex(), QModelIndex());
    }
}

void CommandEditorDialog::showTreeContextMenu(const QPoint &pos)
{
    const QModelIndex index = m_tree->indexAt(pos);
    QMenu menu(this);
    QAction *addCategoryAction = menu.addAction(icons::icon(QStringLiteral("menu_folder")), QStringLiteral("Добавить категорию"));
    QAction *addCommandAction = menu.addAction(icons::icon(QStringLiteral("command")), QStringLiteral("Добавить команду"));
    menu.addSeparator();
    QAction *sortAction = menu.addAction(icons::icon(QStringLiteral("menu_sort")), QStringLiteral("Сортировать"));
    menu.addSeparator();
    QAction *deleteAction = menu.addAction(icons::icon(QStringLiteral("menu_delete")), QStringLiteral("Удалить элемент"));
    deleteAction->setEnabled(index.isValid());
    QAction *chosen = menu.exec(m_tree->viewport()->mapToGlobal(pos));
    if (!chosen)
        return;
    // Добавление - по щёлкнутому элементу: папка - внутрь, пустое место - корень.
    const QModelIndex addParent = index.isValid() && !m_model->isCategory(index) ? index.parent() : index;
    if (chosen == addCategoryAction)
        addCategory(false, addParent);
    else if (chosen == addCommandAction)
        addCommand(false, addParent);
    else if (chosen == sortAction)
        sortTree(index);
    else if (chosen == deleteAction)
        deleteItem();
}

void CommandEditorDialog::updateDeleteButtonState(const QModelIndex &current)
{
    m_deleteItem->setEnabled(current.isValid());
}

QModelIndex CommandEditorDialog::resolveSortTarget(const QModelIndex &index)
{
    if (!index.isValid())
        return {};
    return index.data(TaskEditModel::DataRole).isValid() ? index.parent() : index;
}

void CommandEditorDialog::sortGroupInPlace(const QModelIndex &parent)
{
    // Категории раньше задач, внутри - натуральный порядок без учёта регистра.
    const int n = m_model->rowCount(parent);
    if (n < 2)
        return;
    QStandardItem *parentItem = parent.isValid() ? m_model->itemFromIndex(parent) : m_model->invisibleRootItem();
    QList<QList<QStandardItem *>> rows;
    for (int i = 0; i < n; ++i)
        rows.prepend(parentItem->takeRow(n - 1 - i));
    std::stable_sort(rows.begin(), rows.end(), [](const QList<QStandardItem *> &a, const QList<QStandardItem *> &b) {
        const bool aTask = a.first()->data(TaskEditModel::DataRole).isValid();
        const bool bTask = b.first()->data(TaskEditModel::DataRole).isValid();
        if (aTask != bTask)
            return !aTask;
        return naturalLess(a.first()->text(), b.first()->text());
    });
    for (const QList<QStandardItem *> &row : rows)
        parentItem->appendRow(row);
}

void CommandEditorDialog::sortTreeRecursive(const QModelIndex &parent)
{
    sortGroupInPlace(parent);
    for (int row = 0; row < m_model->rowCount(parent); ++row) {
        const QModelIndex child = m_model->index(row, 0, parent);
        if (m_model->rowCount(child) > 0)
            sortTreeRecursive(child);
    }
}

void CommandEditorDialog::sortTree(std::optional<QModelIndex> target)
{
    // Выбранная папка (или родитель задачи); без выделения - всё дерево.
    const QModelIndex group = resolveSortTarget(target ? *target : m_tree->currentIndex());
    const bool wholeTree = !group.isValid();
    const std::set<QStringList> expanded = m_expand ? std::set<QStringList>() : collectExpandedPaths();
    const std::optional<QStringList> selected = indexPathText(m_tree->currentIndex());
    if (wholeTree)
        sortTreeRecursive(QModelIndex());
    else
        sortGroupInPlace(group);
    if (m_expand)
        m_tree->expandAll();
    else
        restoreExpandedPaths(expanded);
    applyTreeFilter();
    restoreSelectionByPath(selected);
    setModified();
}

std::optional<QStringList> CommandEditorDialog::indexPathText(const QModelIndex &index) const
{
    if (!index.isValid())
        return std::nullopt;
    QStringList parts;
    for (QModelIndex walk = index; walk.isValid(); walk = walk.parent())
        parts.prepend(m_model->data(walk, Qt::DisplayRole).toString());
    return parts;
}

void CommandEditorDialog::restoreSelectionByPath(const std::optional<QStringList> &path)
{
    auto reset = [this] {
        m_tree->clearSelection();
        m_tree->setCurrentIndex(QModelIndex());
        onSelectionChanged(QModelIndex(), QModelIndex());
    };
    if (!path || path->isEmpty()) {
        reset();
        return;
    }
    QModelIndex index;
    for (const QString &name : *path) {
        QModelIndex match;
        for (int row = 0; row < m_model->rowCount(index); ++row) {
            const QModelIndex candidate = m_model->index(row, 0, index);
            if (m_model->data(candidate, Qt::DisplayRole).toString() == name && !m_tree->isRowHidden(row, index)) {
                match = candidate;
                break;
            }
        }
        if (!match.isValid()) {
            reset();
            return;
        }
        index = match;
    }
    m_tree->setCurrentIndex(index);
}

std::set<QStringList> CommandEditorDialog::collectExpandedPaths() const
{
    std::set<QStringList> expanded;
    std::function<void(const QModelIndex &)> walk = [&](const QModelIndex &parent) {
        for (int row = 0; row < m_model->rowCount(parent); ++row) {
            const QModelIndex index = m_model->index(row, 0, parent);
            if (m_model->rowCount(index) == 0)
                continue;
            if (m_tree->isExpanded(index)) {
                expanded.insert(indexPathText(index).value_or(QStringList()));
                walk(index);
            }
        }
    };
    walk(QModelIndex());
    return expanded;
}

void CommandEditorDialog::restoreExpandedPaths(const std::set<QStringList> &expanded)
{
    std::function<void(const QModelIndex &)> walk = [&](const QModelIndex &parent) {
        for (int row = 0; row < m_model->rowCount(parent); ++row) {
            const QModelIndex index = m_model->index(row, 0, parent);
            if (m_model->rowCount(index) == 0)
                continue;
            const QStringList path = indexPathText(index).value_or(QStringList());
            if (!path.isEmpty() && expanded.count(path))
                m_tree->expand(index);
            walk(index);
        }
    };
    walk(QModelIndex());
}

QModelIndex CommandEditorDialog::resolveAddParent(bool toRoot, std::optional<QModelIndex> parent) const
{
    if (parent)
        return *parent;
    if (toRoot)
        return {};
    return currentOrRootIndex();
}

void CommandEditorDialog::addCategoryNamed(const QString &name, const QModelIndex &parent)
{
    if (m_model->addItem(parent, QJsonObject{{name, QJsonArray()}}, true)) {
        m_tree->expand(parent);
        selectLastChild(parent);
        setModified();
    }
}

void CommandEditorDialog::addCategory(bool toRoot, std::optional<QModelIndex> parentIndex)
{
    const QModelIndex parent = resolveAddParent(toRoot, parentIndex);
    bool ok = false;
    const QString name = QInputDialog::getText(this, QStringLiteral("Добавить категорию"),
                                               QStringLiteral("Введите имя новой категории:"), QLineEdit::Normal, QString(), &ok)
                             .trimmed();
    if (ok && !name.isEmpty())
        addCategoryNamed(name, parent);
    else if (ok)
        QMessageBox::warning(this, QStringLiteral("Ошибка"), QStringLiteral("Имя категории не может быть пустым."));
}

void CommandEditorDialog::addCommandNamed(const QString &name, const QModelIndex &parent)
{
    QJsonObject data = m_model->defaultTask();
    data.insert(QStringLiteral("name"), name);
    data.insert(QStringLiteral("commands"), QJsonArray());
    if (m_model->addItem(parent, data, false)) {
        m_tree->expand(parent);
        selectLastChild(parent);
        setModified();
    }
}

void CommandEditorDialog::addCommand(bool toRoot, std::optional<QModelIndex> parentIndex)
{
    const QModelIndex parent = resolveAddParent(toRoot, parentIndex);
    if (parent.isValid() && !m_model->isCategory(parent)) {
        QMessageBox::warning(this, QStringLiteral("Ошибка"),
                             QStringLiteral("Команду можно добавить только в категорию или в корень дерева."));
        return;
    }
    bool ok = false;
    const QString name = QInputDialog::getText(this, QStringLiteral("Добавить команду"),
                                               QStringLiteral("Введите имя новой команды:"), QLineEdit::Normal, QString(), &ok)
                             .trimmed();
    if (ok && !name.isEmpty())
        addCommandNamed(name, parent);
    else if (ok)
        QMessageBox::warning(this, QStringLiteral("Ошибка"), QStringLiteral("Имя команды не может быть пустым."));
}

void CommandEditorDialog::selectLastChild(const QModelIndex &parent)
{
    // Скрытый фильтром элемент не выделяется.
    const int row = m_model->rowCount(parent) - 1;
    if (row < 0 || m_tree->isRowHidden(row, parent))
        return;
    m_tree->setCurrentIndex(m_model->index(row, 0, parent));
}

void CommandEditorDialog::deleteItem()
{
    const QModelIndex current = m_tree->currentIndex();
    if (!current.isValid()) {
        QMessageBox::warning(this, QStringLiteral("Ошибка"), QStringLiteral("Сначала выберите элемент для удаления."));
        return;
    }
    const QString name = m_model->data(current, Qt::DisplayRole).toString();
    if (QMessageBox::question(this, QStringLiteral("Подтверждение удаления"),
                              QStringLiteral("Вы уверены, что хотите удалить '%1'?").arg(name),
                              QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes)
        return;
    if (m_model->removeItem(current)) {
        m_modified = true;
        m_tree->clearSelection();
        m_tree->setCurrentIndex(QModelIndex());
        updateDeleteButtonState(QModelIndex());
    } else {
        QMessageBox::critical(this, QStringLiteral("Ошибка"), QStringLiteral("Не удалось удалить элемент."));
    }
}

void CommandEditorDialog::applyChanges(std::function<void(bool)> done)
{
    if (!m_modified) {
        if (done)
            done(true);
        return;
    }
    m_connection->request("PUT", QStringLiteral("/commands"), QJsonObject{{QStringLiteral("tasks"), data()}}, {}, this,
                          [this, done](const ApiResult &result) {
                              if (!result.ok) {
                                  if (result.code == QLatin1String("storage"))
                                      QMessageBox::critical(this, QStringLiteral("Ошибка"),
                                                            QStringLiteral("Не удалось сохранить в файл: %1").arg(result.message));
                                  else
                                      QMessageBox::critical(this, QStringLiteral("Ошибка"),
                                                            QStringLiteral("Не удалось сохранить задачи.\n\n%1").arg(result.message));
                                  if (done)
                                      done(false);
                                  return;
                              }
                              m_modified = false;
                              if (done)
                                  done(true);
                          });
}

QStringList CommandEditorDialog::currentParams() const
{
    QStringList params;
    if (const std::optional<QJsonObject> data = m_model->taskData(m_tree->currentIndex()))
        for (const QJsonValue &param : data->value(QStringLiteral("params")).toArray())
            params.append(param.toString());
    return params;
}

void CommandEditorDialog::exportCommands()
{
    const QModelIndex current = m_tree->currentIndex();
    if (!current.isValid()) {
        QMessageBox::warning(this, QStringLiteral("Предупреждение"), QStringLiteral("Сначала выберите команду для экспорта"));
        return;
    }
    std::optional<QJsonObject> data = m_model->taskData(current);
    if (!data) {
        QMessageBox::warning(this, QStringLiteral("Предупреждение"), QStringLiteral("Не удалось получить данные команды"));
        return;
    }
    // Без имени и iid: импорт в другую задачу не получает чужую идентичность.
    data->remove(QStringLiteral("name"));
    data->remove(QStringLiteral("iid"));
    ExportCommandDialog dialog(this, *data);
    dialog.exec();
}

void CommandEditorDialog::importCommands()
{
    ImportCommandDialog dialog(this);
    if (dialog.exec() != QDialog::Accepted)
        return;
    const ImportCommandDialog::Decoded result = dialog.decodedCommand();
    if (!result.error.isEmpty()) {
        QMessageBox::critical(this, QStringLiteral("Ошибка"), result.error);
        return;
    }
    const QModelIndex current = m_tree->currentIndex();
    if (result.isFullCommand) {
        // Полная задача: все поля, кроме имени; iid текущей задачи сохраняется.
        if (!current.isValid()) {
            QMessageBox::warning(this, QStringLiteral("Предупреждение"), QStringLiteral("Сначала выберите команду для обновления"));
            return;
        }
        const std::optional<QJsonObject> existing = m_model->taskData(current);
        if (!existing)
            return;
        QJsonObject data = result.data.toObject();
        data.insert(QStringLiteral("name"), existing->value(QStringLiteral("name")));
        data.remove(QStringLiteral("iid"));
        m_model->updateItem(current, data);
        updateEditorFromSelection();
        setModified();
        QMessageBox::information(this, QStringLiteral("Успех"), QStringLiteral("Команда успешно обновлена"));
        return;
    }
    if (!current.isValid()) {
        QMessageBox::warning(this, QStringLiteral("Предупреждение"), QStringLiteral("Сначала выберите команду для импорта"));
        return;
    }
    std::optional<QJsonObject> data = m_model->taskData(current);
    if (!data)
        return;
    QJsonArray steps = data->value(QStringLiteral("commands")).toArray();
    for (const QJsonValue &value : result.data.toArray()) {
        QJsonObject step = value.toObject();
        if (step.contains(QStringLiteral("type")) && step.contains(QStringLiteral("text"))) {
            step.insert(QStringLiteral("type"), step.value(QStringLiteral("type")).toString().toLower());
            steps.append(step);
        }
    }
    data->insert(QStringLiteral("commands"), steps);
    m_model->updateItem(current, *data);
    updateEditorFromSelection();
    setModified();
    QMessageBox::information(this, QStringLiteral("Успех"), QStringLiteral("Команды успешно импортированы"));
}

void CommandEditorDialog::importFromServer()
{
    // Набор с сервера попадает в черновик редактора; сохранённые задачи не меняются.
    if (m_downloading)
        return;
    m_downloading = true;
    m_importServer->setEnabled(false);
    m_connection->request(
        "POST", QStringLiteral("/commands/download"), QJsonValue(), {}, this,
        [this](const ApiResult &download) {
            m_downloading = false;
            m_importServer->setEnabled(true);
            const QJsonObject result = download.object();
            if (!download.ok || !result.value(QStringLiteral("success")).toBool()) {
                QMessageBox::critical(this, QStringLiteral("Ошибка импорта"),
                                      download.ok ? result.value(QStringLiteral("message")).toString() : download.message);
                return;
            }
            const QJsonValue tasks = result.value(QStringLiteral("data"));
            const QString content = QString::fromUtf8(tasks.isArray() ? QJsonDocument(tasks.toArray()).toJson()
                                                                      : QJsonDocument(tasks.toObject()).toJson());
            const QJsonArray existing = data();
            QJsonObject body{{QStringLiteral("content"), content}, {QStringLiteral("existing"), existing}};
            m_connection->request("POST", QStringLiteral("/commands/import-preview"), body, {}, this,
                                  [this, body](const ApiResult &preview) mutable {
                                      if (!preview.ok) {
                                          QMessageBox::critical(this, QStringLiteral("Ошибка импорта"), preview.message);
                                          return;
                                      }
                                      const QJsonObject info = preview.object();
                                      CommandImportDialog dialog(info.value(QStringLiteral("stats")).toObject(),
                                                                 info.value(QStringLiteral("local_count")).toInt(), this);
                                      if (dialog.exec() != QDialog::Accepted)
                                          return;
                                      body.insert(QStringLiteral("mode"), dialog.selectedMode());
                                      const QJsonArray conflicts = info.value(QStringLiteral("conflicts")).toArray();
                                      if (dialog.selectedMode() == QLatin1String("merge") && !conflicts.isEmpty()) {
                                          CommandConflictDialog conflictDialog(conflicts, this);
                                          if (conflictDialog.exec() != QDialog::Accepted)
                                              return;
                                          body.insert(QStringLiteral("resolution"), conflictDialog.resolution());
                                      }
                                      m_connection->request(
                                          "POST", QStringLiteral("/commands/import"), body, {}, this, [this](const ApiResult &imported) {
                                              if (!imported.ok) {
                                                  QMessageBox::critical(this, QStringLiteral("Ошибка импорта"), imported.message);
                                                  return;
                                              }
                                              m_model->loadData(imported.object().value(QStringLiteral("tasks")).toArray());
                                              onSelectionChanged(QModelIndex(), QModelIndex());
                                              applyTreeFilter();
                                              m_modified = true;
                                              const QString warnings = importWarningsText(imported.object());
                                              if (!warnings.isEmpty())
                                                  QMessageBox::warning(this, QStringLiteral("Импорт задач"), warnings);
                                          });
                                  });
        },
        30'000);
}

void CommandEditorDialog::importAnsible()
{
    // Выбрана задача - одиночный импорт пишется в неё (имя и поля заменяются, iid остаётся);
    // иначе новые задачи: в выбранную папку, в папку выбранной задачи или в корень.
    AnsibleImportDialog dialog(m_connection, this);
    if (dialog.exec() != QDialog::Accepted)
        return;
    const QJsonArray tasks = dialog.tasks();
    if (tasks.isEmpty()) {
        QMessageBox::warning(this, QStringLiteral("Предупреждение"), QStringLiteral("Нет задач для импорта"));
        return;
    }
    const QModelIndex current = m_tree->currentIndex();
    if (tasks.size() == 1 && current.isValid() && !m_model->isCategory(current)) {
        importAnsibleInto(current, tasks.first().toObject(), dialog.warnings());
        return;
    }
    const QModelIndex parent = resolveAddParent(false, std::nullopt);
    if (parent.isValid() && !m_model->isCategory(parent)) {
        QMessageBox::warning(this, QStringLiteral("Ошибка"),
                             QStringLiteral("Команду можно добавить только в категорию или в корень дерева."));
        return;
    }
    int added = 0;
    for (const QJsonValue &task : tasks)
        if (m_model->addItem(parent, task.toObject(), false))
            ++added;
    if (added) {
        m_tree->expand(parent);
        updateEditorFromSelection();
        setModified();
        showAnsibleSuccess(dialog.warnings(), added);
    }
}

void CommandEditorDialog::importAnsibleInto(const QModelIndex &index, QJsonObject task, const QStringList &warnings)
{
    // Непустые команды заменяются только после вопроса.
    const std::optional<QJsonObject> old = m_model->taskData(index);
    if (!old)
        return;
    const QJsonArray commands = old->value(QStringLiteral("commands")).toArray();
    if (!commands.isEmpty() &&
        QMessageBox::question(this, QStringLiteral("Задача не пуста"),
                              QStringLiteral("В задаче '%1' уже есть команды (%2). Заменить их импортом?")
                                  .arg(old->value(QStringLiteral("name")).toString(QStringLiteral("Без имени")))
                                  .arg(commands.size()),
                              QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes)
        return;
    // Без iid импорта: задача сохраняет свою идентичность.
    task.remove(QStringLiteral("iid"));
    if (m_model->updateItem(index, task)) {
        updateEditorFromSelection();
        setModified();
        showAnsibleSuccess(warnings, 1);
    }
}

void CommandEditorDialog::showAnsibleSuccess(const QStringList &warnings, int added)
{
    // Итог импорта с предупреждениями (не больше 10).
    QString text = QStringLiteral("Импортировано задач: %1").arg(added);
    if (!warnings.isEmpty()) {
        QString shown = warnings.mid(0, 10).join(QLatin1Char('\n'));
        if (warnings.size() > 10)
            shown += QStringLiteral("\n... и еще %1").arg(warnings.size() - 10);
        text += QStringLiteral("\n\nПредупреждения:\n") + shown;
    }
    QMessageBox::information(this, QStringLiteral("Успех"), text);
}

void CommandEditorDialog::editParams()
{
    const QModelIndex current = m_tree->currentIndex();
    std::optional<QJsonObject> data = m_model->taskData(current);
    if (!data)
        return;
    const QStringList params = currentParams();
    ParamsInputDialog dialog(params, this);
    if (dialog.exec() != QDialog::Accepted)
        return;
    const QStringList updated = dialog.params();
    if (updated == params)
        return;
    data->insert(QStringLiteral("params"), QJsonArray::fromStringList(updated));
    if (m_model->updateItem(current, *data)) {
        updateEditorFromSelection();
        setModified();
    }
}

void CommandEditorDialog::appendStep(const QJsonObject &step)
{
    const QModelIndex current = m_tree->currentIndex();
    std::optional<QJsonObject> data = m_model->taskData(current);
    if (!data)
        return;
    QJsonArray steps = data->value(QStringLiteral("commands")).toArray();
    steps.append(step);
    data->insert(QStringLiteral("commands"), steps);
    m_model->updateItem(current, *data);
    updateEditorFromSelection();
    setModified();
}

void CommandEditorDialog::addStepOfType(const QString &type)
{
    if (!m_model->taskData(m_tree->currentIndex()))
        return;
    QJsonObject step{{QStringLiteral("type"), type}, {QStringLiteral("text"), QString()}};
    if (type == QLatin1String("sftp")) {
        SftpCommandEditorDialog dialog(this, QStringLiteral("sftp  "), currentParams());
        if (dialog.exec() != QDialog::Accepted)
            return;
        step.insert(QStringLiteral("text"), dialog.text());
    } else {
        const bool ssh = type == QLatin1String("ssh");
        BashEditorDialog dialog(this, QString(), currentParams(), ssh ? std::optional<bool>(false) : std::nullopt,
                                ssh ? std::optional<bool>(false) : std::nullopt);
        if (!ssh)
            dialog.setWindowTitle(QStringLiteral("Команды на локальном компьютере"));
        if (dialog.exec() != QDialog::Accepted)
            return;
        step.insert(QStringLiteral("text"), dialog.text());
        if (ssh) {
            step.insert(QStringLiteral("background"), dialog.background());
            step.insert(QStringLiteral("desktop_session"), dialog.desktopSession());
        }
    }
    appendStep(step);
}

void CommandEditorDialog::editStep(int row)
{
    const QModelIndex current = m_tree->currentIndex();
    std::optional<QJsonObject> data = m_model->taskData(current);
    if (!data || !data->contains(QStringLiteral("commands")))
        return;
    QJsonArray steps = data->value(QStringLiteral("commands")).toArray();
    if (row < 0 || row >= steps.size())
        return;
    QJsonObject step = steps.at(row).toObject();
    const QString type = step.value(QStringLiteral("type")).toString(QStringLiteral("ssh"));
    const QString text = step.value(QStringLiteral("text")).toString();
    QString newText;
    bool newBackground = false;
    bool newDesktop = false;
    if (type == QLatin1String("sftp")) {
        SftpCommandEditorDialog dialog(this, text, currentParams());
        if (dialog.exec() != QDialog::Accepted)
            return;
        newText = dialog.text();
    } else if (type == QLatin1String("ssh") || type == QLatin1String("local")) {
        const bool ssh = type == QLatin1String("ssh");
        BashEditorDialog dialog(this, text, currentParams(),
                                ssh ? std::optional<bool>(step.value(QStringLiteral("background")).toBool(false)) : std::nullopt,
                                ssh ? std::optional<bool>(desktopSessionForStep(step)) : std::nullopt);
        if (!ssh)
            dialog.setWindowTitle(QStringLiteral("Команды на локальном компьютере"));
        if (dialog.exec() != QDialog::Accepted)
            return;
        newText = dialog.text();
        newBackground = ssh && dialog.background();
        newDesktop = ssh && dialog.desktopSession();
    } else {
        return;
    }
    if (newText == text && newBackground == step.value(QStringLiteral("background")).toBool(false) &&
        newDesktop == desktopSessionForStep(step))
        return;
    step.insert(QStringLiteral("text"), newText);
    if (type == QLatin1String("ssh")) {
        step.insert(QStringLiteral("background"), newBackground);
        step.insert(QStringLiteral("desktop_session"), newDesktop);
    }
    steps.replace(row, step);
    data->insert(QStringLiteral("commands"), steps);
    m_model->updateItem(current, *data);
    updateEditorFromSelection();
    setModified();
}

void CommandEditorDialog::deleteSelectedStep()
{
    // Вопрос задаётся, только когда есть что удалять.
    const int row = m_commands->currentRow();
    if (row < 0)
        return;
    if (QMessageBox::question(this, QStringLiteral("Удаление команды"), QStringLiteral("Действительно удалить команду?"),
                              QMessageBox::Yes | QMessageBox::No) != QMessageBox::Yes)
        return;
    const QModelIndex current = m_tree->currentIndex();
    std::optional<QJsonObject> data = m_model->taskData(current);
    if (!data || !data->contains(QStringLiteral("commands")))
        return;
    QJsonArray steps = data->value(QStringLiteral("commands")).toArray();
    if (row < steps.size()) {
        steps.removeAt(row);
        data->insert(QStringLiteral("commands"), steps);
        m_model->updateItem(current, *data);
        updateEditorFromSelection();
    }
    setModified();
}

void CommandEditorDialog::updateEditorFromSelection()
{
    loadEditor(m_tree->currentIndex());
}

void CommandEditorDialog::setModified()
{
    m_modified = true;
}

void CommandEditorDialog::reject()
{
    // Закрытие с несохранёнными правками: сохранить, не сохранять или остаться.
    if (!m_modified) {
        QDialog::reject();
        return;
    }
    const auto answer = QMessageBox::question(this, QStringLiteral("Предупреждение"), QStringLiteral("Сохранить изменения?"),
                                              QMessageBox::Yes | QMessageBox::No | QMessageBox::Cancel, QMessageBox::Cancel);
    if (answer == QMessageBox::Yes) {
        applyChanges([this](bool ok) {
            if (ok)
                accept();
        });
    } else if (answer == QMessageBox::No) {
        QDialog::reject();
    }
}

} // namespace dno
