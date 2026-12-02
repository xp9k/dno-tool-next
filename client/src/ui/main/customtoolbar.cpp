#include "ui/main/customtoolbar.h"

#include "core/coreconnection.h"
#include "ui/common/icons.h"

#include <QAction>
#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QPushButton>
#include <QSpinBox>
#include <QSplitter>
#include <QToolButton>
#include <QTreeWidget>
#include <QUuid>
#include <QVBoxLayout>

namespace dno {

namespace {

// Плоские кнопки редактора панелей.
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

QToolButton *flatButton(QWidget *parent, const QString &iconKey, const QString &tip)
{
    auto *button = new QToolButton(parent);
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

QString themeKey(const QString &spec)
{
    const QString s = spec.trimmed();
    if (s.startsWith(QLatin1String("theme:")))
        return s.mid(6);
    if (s.isEmpty() || s.startsWith(QLatin1String("pack:")) || s.startsWith(QLatin1String("color:")) ||
        s.startsWith(QLatin1String("file:")) || s.contains(QLatin1Char('/')) || s.contains(QLatin1Char('\\')) ||
        s.toLower().endsWith(QLatin1String(".svg")) || s.toLower().endsWith(QLatin1String(".png")))
        return {};
    return s;
}

QString itemPath(QTreeWidgetItem *item)
{
    QStringList parts;
    for (QTreeWidgetItem *walk = item; walk; walk = walk->parent())
        parts.prepend(walk->text(0));
    return parts.join(QStringLiteral(" / "));
}

} // namespace

int sanitizePanelIconSize(int value)
{
    return value < PanelIconSizeMin || value > PanelIconSizeMax ? PanelIconSizeDefault : value;
}

QList<CustomToolbarPanel> panelsFromJson(const QJsonArray &array)
{
    QList<CustomToolbarPanel> panels;
    for (const QJsonValue &value : array) {
        const QJsonObject p = value.toObject();
        CustomToolbarPanel panel;
        panel.iid = p.value(QStringLiteral("iid")).toString();
        panel.name = p.value(QStringLiteral("name")).toString();
        panel.iconSize = p.value(QStringLiteral("icon_size")).toInt(PanelIconSizeDefault);
        panel.showName = p.value(QStringLiteral("show_name")).toBool(true);
        for (const QJsonValue &b : p.value(QStringLiteral("buttons")).toArray()) {
            const QJsonObject button = b.toObject();
            panel.buttons.append({button.value(QStringLiteral("iid")).toString(), button.value(QStringLiteral("name")).toString(),
                                  button.value(QStringLiteral("task_iid")).toString(),
                                  button.value(QStringLiteral("icon")).toString()});
        }
        panels.append(panel);
    }
    return panels;
}

QJsonArray panelsToJson(const QList<CustomToolbarPanel> &panels)
{
    QJsonArray array;
    for (const CustomToolbarPanel &panel : panels) {
        QJsonArray buttons;
        for (const CustomToolbarButton &button : panel.buttons)
            buttons.append(QJsonObject{{QStringLiteral("iid"), button.iid},
                                       {QStringLiteral("name"), button.name},
                                       {QStringLiteral("task_iid"), button.taskIid},
                                       {QStringLiteral("icon"), button.icon}});
        array.append(QJsonObject{{QStringLiteral("iid"), panel.iid},
                                 {QStringLiteral("name"), panel.name},
                                 {QStringLiteral("buttons"), buttons},
                                 {QStringLiteral("icon_size"), panel.iconSize},
                                 {QStringLiteral("show_name"), panel.showName}});
    }
    return array;
}

// --- CustomCommandToolbar ------------------------------------------------------------------

CustomCommandToolbar::CustomCommandToolbar(const QString &panelIid, QWidget *parent)
    : BaseToolbar(parent), m_panelIid(panelIid)
{
}

int CustomCommandToolbar::setPanelIconSize(int size)
{
    // Штатный QSS фиксирует кнопки 32x32: для больших иконок бокс кнопок и высота растут.
    size = sanitizePanelIconSize(size);
    setIconSize(QSize(size, size));
    const int box = qMax(PanelIconSizeDefault, size);
    if (box == PanelIconSizeDefault)
        setStyleSheet(toolbarQss());
    else
        setStyleSheet(toolbarQss().replace(QStringLiteral("32px"), QStringLiteral("%1px").arg(box)));
    setFixedHeight(box + 4);
    return size;
}

void CustomCommandToolbar::rebuild(const CustomToolbarPanel &panel, const TaskResolver &resolver)
{
    QLabel *oldLabel = m_nameLabel;
    clear();
    // clear() снимает действия, но виджет прошлого названия остаётся ребёнком тулбара.
    if (oldLabel) {
        oldLabel->hide();
        oldLabel->deleteLater();
    }
    m_nameLabel = nullptr;
    m_nameAction = nullptr;
    setPanelIconSize(panel.iconSize);
    if (panel.showName) {
        m_nameLabel = new QLabel(panel.name, this);
        m_nameLabel->setObjectName(QStringLiteral("custom_toolbar_name"));
        m_nameAction = addWidget(m_nameLabel);
        addSeparator();
    }
    for (const CustomToolbarButton &button : panel.buttons) {
        const auto [exists, display] = resolver ? resolver(button.taskIid) : std::pair<bool, QString>{true, QString()};
        QString text = button.name;
        if (text.isEmpty())
            text = display.isEmpty() ? QStringLiteral("?") : display;
        auto *action = new QAction(text, this);
        const QString key = themeKey(button.icon);
        if (!key.isEmpty()) {
            action->setIcon(icons::icon(key));
            action->setProperty("dnoIconKey", key);
        } else {
            action->setIcon(icons::customIcon(button.icon));
        }
        QString tip = button.name.isEmpty() ? display : button.name;
        if (!display.isEmpty() && display != tip)
            tip = QStringLiteral("%1 - %2").arg(tip, display);
        if (!exists) {
            tip = (tip + QStringLiteral(" (команда удалена)")).trimmed();
            if (button.icon.isEmpty())
                action->setIcon(icons::icon(QStringLiteral("result_warning")));
        }
        action->setToolTip(tip);
        const QString taskIid = button.taskIid;
        connect(action, &QAction::triggered, this, [this, taskIid] { emit commandRequested(taskIid); });
        addAction(action);
    }
    // Контекстное меню панели - настройка (обрабатывает главное окно).
    setContextMenuPolicy(Qt::CustomContextMenu);
}

void CustomCommandToolbar::refreshIcons(const CustomToolbarPanel &panel)
{
    // Иконки паков и файлов перечитываются под новую палитру.
    QHash<QString, QString> specByName;
    for (const CustomToolbarButton &button : panel.buttons)
        specByName.insert(button.name, button.icon);
    for (QAction *action : actions()) {
        if (action->isSeparator() || action == m_nameAction)
            continue;
        if (!action->property("dnoIconKey").toString().isEmpty())
            continue;
        action->setIcon(icons::customIcon(specByName.value(action->text())));
    }
}

// --- CommandPickerDialog -------------------------------------------------------------------

CommandPickerDialog::CommandPickerDialog(const QJsonArray &commands, QWidget *parent) : QDialog(parent)
{
    setSizeGripEnabled(true);
    setWindowTitle(QStringLiteral("Выбор команды"));
    resize(520, 480);
    auto *layout = new QVBoxLayout(this);
    m_search = new QLineEdit(this);
    m_search->setPlaceholderText(QStringLiteral("Поиск команды..."));
    m_search->setClearButtonEnabled(true);
    connect(m_search, &QLineEdit::textChanged, this, &CommandPickerDialog::applyFilter);
    layout->addWidget(m_search);
    m_tree = new QTreeWidget(this);
    m_tree->setHeaderHidden(true);
    m_tree->setIconSize(QSize(20, 20));
    connect(m_tree, &QTreeWidget::itemDoubleClicked, this, [this](QTreeWidgetItem *item, int) {
        // Двойной щелчок по папке - раскрыть, по команде - выбрать.
        if (item->data(0, Qt::UserRole).toString().isEmpty()) {
            item->setExpanded(!item->isExpanded());
            return;
        }
        accept();
    });
    layout->addWidget(m_tree);
    populate(nullptr, commands);
    m_tree->expandAll();
    if (m_tree->topLevelItemCount())
        m_tree->setCurrentItem(m_tree->topLevelItem(0));
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    connect(buttons, &QDialogButtonBox::accepted, this, &CommandPickerDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    layout->addWidget(buttons);
}

void CommandPickerDialog::populate(QTreeWidgetItem *parent, const QJsonArray &items)
{
    for (const QJsonValue &value : items) {
        if (!value.isObject())
            continue;
        const QJsonObject item = value.toObject();
        QTreeWidgetItem *node = nullptr;
        if (item.contains(QStringLiteral("name")) && item.contains(QStringLiteral("commands"))) {
            node = new QTreeWidgetItem({item.value(QStringLiteral("name")).toString(QStringLiteral("Без имени"))});
            node->setIcon(0, icons::icon(QStringLiteral("command")));
            const QString iid = item.value(QStringLiteral("iid")).toString();
            node->setData(0, Qt::UserRole, iid);
            if (!iid.isEmpty())
                m_tasks.insert(iid, item);
        } else if (item.size() == 1) {
            const QString folder = item.keys().first();
            if (!item.value(folder).isArray())
                continue;
            node = new QTreeWidgetItem({folder});
            node->setIcon(0, icons::icon(QStringLiteral("folder")));
            node->setData(0, Qt::UserRole, QString());
        } else {
            continue;
        }
        if (parent)
            parent->addChild(node);
        else
            m_tree->addTopLevelItem(node);
        if (item.size() == 1 && !item.contains(QStringLiteral("commands")))
            populate(node, item.value(item.keys().first()).toArray());
    }
}

void CommandPickerDialog::applyFilter(const QString &text)
{
    // Строка скрыта, если нет совпадения ни в её пути, ни у потомков.
    const QString query = text.toCaseFolded().trimmed();
    std::function<bool(QTreeWidgetItem *)> walk = [&](QTreeWidgetItem *item) -> bool {
        const int count = item ? item->childCount() : m_tree->topLevelItemCount();
        bool anyVisible = false;
        for (int row = 0; row < count; ++row) {
            QTreeWidgetItem *child = item ? item->child(row) : m_tree->topLevelItem(row);
            if (query.isEmpty()) {
                child->setHidden(false);
                walk(child);
                continue;
            }
            const bool childMatched = walk(child);
            const bool matched = itemPath(child).toCaseFolded().contains(query) || childMatched;
            child->setHidden(!matched);
            if (matched) {
                anyVisible = true;
                if (childMatched)
                    child->setExpanded(true);
            }
        }
        return anyVisible;
    };
    walk(nullptr);
    if (query.isEmpty())
        return;
    if (QTreeWidgetItem *current = m_tree->currentItem(); current && current->isHidden())
        m_tree->setCurrentItem(nullptr);
}

void CommandPickerDialog::accept()
{
    QTreeWidgetItem *item = m_tree->currentItem();
    if (!item) {
        QDialog::reject();
        return;
    }
    const QString iid = item->data(0, Qt::UserRole).toString();
    if (iid.isEmpty())
        return;
    if (!m_tasks.contains(iid)) {
        QDialog::reject();
        return;
    }
    QJsonObject task = m_tasks.value(iid);
    task.insert(QStringLiteral("_path"), itemPath(item));
    m_selected = task;
    QDialog::accept();
}

// --- IconPickerDialog ----------------------------------------------------------------------

IconPickerDialog::IconPickerDialog(const QString &currentSpec, QWidget *parent) : QDialog(parent), m_resultSpec(currentSpec)
{
    setSizeGripEnabled(true);
    setWindowTitle(QStringLiteral("Выбор иконки"));
    resize(620, 520);
    auto *layout = new QVBoxLayout(this);
    auto *top = new QHBoxLayout;
    m_source = new QComboBox(this);
    m_source->addItems({QStringLiteral("Пак"), QStringLiteral("Пак цветной"), QStringLiteral("Тема"), QStringLiteral("Свои")});
    top->addWidget(m_source);
    m_search = new QLineEdit(this);
    m_search->setPlaceholderText(QStringLiteral("Поиск..."));
    m_search->setClearButtonEnabled(true);
    top->addWidget(m_search, 1);
    layout->addLayout(top);
    auto *mid = new QHBoxLayout;
    m_list = new QListWidget(this);
    m_list->setIconSize(QSize(24, 24));
    connect(m_list, &QListWidget::itemSelectionChanged, this, &IconPickerDialog::preview);
    connect(m_list, &QListWidget::itemDoubleClicked, this, [this] { accept(); });
    mid->addWidget(m_list, 1);
    auto *right = new QVBoxLayout;
    m_preview = new QLabel(QStringLiteral("?"), this);
    m_preview->setFixedSize(96, 96);
    m_preview->setAlignment(Qt::AlignCenter);
    m_preview->setStyleSheet(QStringLiteral("border: 1px solid palette(mid); font-size: 40px;"));
    right->addWidget(m_preview);
    m_specLabel = new QLabel(QString(), this);
    m_specLabel->setWordWrap(true);
    m_specLabel->setMaximumWidth(180);
    right->addWidget(m_specLabel);
    auto *fileButton = new QPushButton(QStringLiteral("Свой файл..."), this);
    connect(fileButton, &QPushButton::clicked, this, &IconPickerDialog::pickFile);
    right->addWidget(fileButton);
    right->addStretch(1);
    mid->addLayout(right);
    layout->addLayout(mid, 1);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    connect(buttons, &QDialogButtonBox::accepted, this, &IconPickerDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    layout->addWidget(buttons);
    m_themeKeys = icons::keys();
    m_packNames = icons::packNames(QStringLiteral("mono"));
    m_colorNames = icons::packNames(QStringLiteral("color"));
    connect(m_source, &QComboBox::currentIndexChanged, this, [this] { applyFilter(m_search->text()); });
    connect(m_search, &QLineEdit::textChanged, this, &IconPickerDialog::applyFilter);
    applyFilter(QString());
}

QStringList IconPickerDialog::currentNames() const
{
    switch (m_source->currentIndex()) {
    case 1:
        return m_colorNames;
    case 2:
        return m_themeKeys;
    case 3:
        return icons::userIconNames();
    default:
        return m_packNames;
    }
}

QString IconPickerDialog::specFor(const QString &name) const
{
    switch (m_source->currentIndex()) {
    case 1:
        return QStringLiteral("color:") + name;
    case 2:
        return QStringLiteral("theme:") + name;
    case 3:
        return QStringLiteral("file:") + QDir::toNativeSeparators(icons::userIconsDir() + QLatin1Char('/') + name);
    default:
        return QStringLiteral("pack:") + name;
    }
}

void IconPickerDialog::applyFilter(const QString &text)
{
    const QString query = text.trimmed().toLower();
    QStringList names;
    for (const QString &name : currentNames())
        if (query.isEmpty() || name.toLower().contains(query))
            names.append(name);
    // Не больше 400 строк: список должен открываться быстро.
    names = names.mid(0, 400);
    m_list->clear();
    for (const QString &name : names) {
        auto *item = new QListWidgetItem(name);
        const QString spec = specFor(name);
        item->setIcon(icons::customIcon(spec));
        item->setData(Qt::UserRole, spec);
        m_list->addItem(item);
    }
    if (m_list->count())
        m_list->setCurrentRow(0);
}

void IconPickerDialog::preview()
{
    const QList<QListWidgetItem *> items = m_list->selectedItems();
    if (items.isEmpty())
        return;
    const QString spec = items.first()->data(Qt::UserRole).toString();
    m_resultSpec = spec;
    m_specLabel->setText(spec);
    const QPixmap pm = icons::customIcon(spec).pixmap(QSize(64, 64));
    if (!pm.isNull()) {
        m_preview->setPixmap(pm.scaled(QSize(64, 64), Qt::KeepAspectRatio, Qt::SmoothTransformation));
        return;
    }
    m_preview->setText(QStringLiteral("?"));
}

void IconPickerDialog::pickFile()
{
    const QString path = QFileDialog::getOpenFileName(this, QStringLiteral("Своя иконка"), QString(),
                                                      QStringLiteral("Иконки (*.svg *.png);;Все файлы (*)"));
    if (path.isEmpty())
        return;
    // Файл копируется в каталог своих иконок, чтобы путь не устарел.
    const QString dir = icons::userIconsDir();
    QDir().mkpath(dir);
    const QString dest = dir + QLatin1Char('/') + QFileInfo(path).fileName();
    bool copied = QFileInfo(path).absoluteFilePath() == QFileInfo(dest).absoluteFilePath();
    if (!copied) {
        QFile::remove(dest);
        copied = QFile::copy(path, dest);
    }
    m_resultSpec = QStringLiteral("file:") + QDir::toNativeSeparators(copied ? dest : path);
    QDialog::accept();
}

void IconPickerDialog::accept()
{
    const QList<QListWidgetItem *> items = m_list->selectedItems();
    if (!items.isEmpty() && m_resultSpec.isEmpty())
        m_resultSpec = items.first()->data(Qt::UserRole).toString();
    QDialog::accept();
}

// --- CustomToolbarsDialog ------------------------------------------------------------------

CustomToolbarsDialog::CustomToolbarsDialog(CoreConnection *connection, const QList<CustomToolbarPanel> &panels,
                                           std::function<QJsonArray()> commands, TaskResolver resolver, QWidget *parent)
    : QDialog(parent), m_connection(connection), m_panels(panels), m_commands(std::move(commands)),
      m_resolver(std::move(resolver))
{
    setSizeGripEnabled(true);
    setWindowTitle(QStringLiteral("Пользовательские панели"));
    resize(760, 520);
    auto *root = new QVBoxLayout(this);
    auto *split = new QSplitter(Qt::Horizontal, this);
    root->addWidget(split, 1);

    // Слева: панели.
    auto *left = new QWidget(this);
    auto *leftLayout = new QVBoxLayout(left);
    leftLayout->setContentsMargins(0, 0, 0, 0);
    m_panelList = new QListWidget(left);
    connect(m_panelList, &QListWidget::itemSelectionChanged, this, &CustomToolbarsDialog::onPanelSelected);
    leftLayout->addWidget(m_panelList, 1);
    auto *panelRow = new QHBoxLayout;
    panelRow->setSpacing(2);
    QToolButton *panelAdd = flatButton(left, QStringLiteral("menu_add_panel"), QStringLiteral("Добавить панель"));
    connect(panelAdd, &QToolButton::clicked, this, &CustomToolbarsDialog::addPanel);
    QToolButton *panelRename = flatButton(left, QStringLiteral("menu_rename"), QStringLiteral("Переименовать панель"));
    connect(panelRename, &QToolButton::clicked, this, &CustomToolbarsDialog::renamePanel);
    QToolButton *panelDelete = flatButton(left, QStringLiteral("menu_delete"), QStringLiteral("Удалить панель"));
    connect(panelDelete, &QToolButton::clicked, this, &CustomToolbarsDialog::deletePanel);
    for (QToolButton *button : {panelAdd, panelRename, panelDelete})
        panelRow->addWidget(button);
    panelRow->addStretch(1);
    leftLayout->addLayout(panelRow);
    split->addWidget(left);

    // Справа: настройки панели, список кнопок и форма кнопки.
    auto *right = new QWidget(this);
    auto *rightLayout = new QVBoxLayout(right);
    rightLayout->setContentsMargins(0, 0, 0, 0);
    m_iconSize = new QSpinBox(right);
    m_iconSize->setRange(PanelIconSizeMin, PanelIconSizeMax);
    m_iconSize->setSingleStep(4);
    m_iconSize->setSuffix(QStringLiteral(" px"));
    m_iconSize->setToolTip(QStringLiteral("Размер иконок кнопок этой панели (%1-%2 px, %3 - как у обычных панелей)")
                               .arg(PanelIconSizeMin)
                               .arg(PanelIconSizeMax)
                               .arg(PanelIconSizeDefault));
    connect(m_iconSize, &QSpinBox::valueChanged, this, [this](int value) {
        if (m_curPanel >= 0 && m_curPanel < m_panels.size())
            m_panels[m_curPanel].iconSize = sanitizePanelIconSize(value);
    });
    m_showName = new QCheckBox(QStringLiteral("Показывать название"), right);
    m_showName->setToolTip(QStringLiteral("Рисовать название панели в начале тулбара\n(перед разделителем и кнопками)"));
    connect(m_showName, &QCheckBox::toggled, this, [this](bool checked) {
        if (m_curPanel >= 0 && m_curPanel < m_panels.size())
            m_panels[m_curPanel].showName = checked;
    });
    auto *panelBox = new QGroupBox(QStringLiteral("Настройки панели"), right);
    auto *panelBoxLayout = new QVBoxLayout(panelBox);
    panelBoxLayout->setSpacing(4);
    panelBoxLayout->addWidget(m_showName);
    auto *sizeRow = new QHBoxLayout;
    sizeRow->setSpacing(6);
    sizeRow->addWidget(new QLabel(QStringLiteral("Иконки:"), panelBox));
    sizeRow->addWidget(m_iconSize);
    sizeRow->addStretch(1);
    panelBoxLayout->addLayout(sizeRow);
    rightLayout->addWidget(panelBox);

    auto *listBox = new QGroupBox(QStringLiteral("Список кнопок"), right);
    auto *listLayout = new QVBoxLayout(listBox);
    listLayout->setSpacing(4);
    m_buttonList = new QListWidget(listBox);
    connect(m_buttonList, &QListWidget::itemSelectionChanged, this, &CustomToolbarsDialog::onButtonSelected);
    connect(m_buttonList, &QListWidget::itemDoubleClicked, this, [this] { pickCommand(); });
    listLayout->addWidget(m_buttonList, 1);
    auto *buttonRow = new QHBoxLayout;
    buttonRow->setSpacing(2);
    QToolButton *buttonAdd = flatButton(listBox, QStringLiteral("menu_add_command"), QStringLiteral("Добавить кнопку"));
    connect(buttonAdd, &QToolButton::clicked, this, &CustomToolbarsDialog::addButton);
    QToolButton *buttonDelete = flatButton(listBox, QStringLiteral("menu_delete"), QStringLiteral("Удалить кнопку"));
    connect(buttonDelete, &QToolButton::clicked, this, &CustomToolbarsDialog::deleteButton);
    QToolButton *buttonUp = flatButton(listBox, QStringLiteral("menu_up"), QStringLiteral("Переместить вверх"));
    connect(buttonUp, &QToolButton::clicked, this, [this] { moveButton(-1); });
    QToolButton *buttonDown = flatButton(listBox, QStringLiteral("menu_down"), QStringLiteral("Переместить вниз"));
    connect(buttonDown, &QToolButton::clicked, this, [this] { moveButton(1); });
    buttonRow->addWidget(buttonAdd);
    buttonRow->addStretch(1);
    buttonRow->addWidget(buttonDelete);
    buttonRow->addWidget(buttonUp);
    buttonRow->addWidget(buttonDown);
    listLayout->addLayout(buttonRow);

    auto *buttonBox = new QGroupBox(QStringLiteral("Настройки кнопки"), listBox);
    auto *form = new QFormLayout(buttonBox);
    m_nameEdit = new QLineEdit(buttonBox);
    m_nameEdit->setPlaceholderText(QStringLiteral("Название кнопки"));
    connect(m_nameEdit, &QLineEdit::textEdited, this, &CustomToolbarsDialog::onNameEdited);
    form->addRow(QStringLiteral("Название:"), m_nameEdit);
    auto *cmdRow = new QHBoxLayout;
    m_cmdLabel = new QLabel(QStringLiteral("не выбрана"), buttonBox);
    m_cmdLabel->setWordWrap(true);
    cmdRow->addWidget(m_cmdLabel, 1);
    m_cmdButton = new QPushButton(QStringLiteral("Выбрать..."), buttonBox);
    connect(m_cmdButton, &QPushButton::clicked, this, &CustomToolbarsDialog::pickCommand);
    cmdRow->addWidget(m_cmdButton);
    form->addRow(QStringLiteral("Команда:"), cmdRow);
    auto *iconRow = new QHBoxLayout;
    iconRow->setSpacing(8);
    m_iconPreview = new QLabel(QStringLiteral("?"), buttonBox);
    m_iconPreview->setFixedSize(40, 40);
    m_iconPreview->setAlignment(Qt::AlignCenter);
    m_iconPreview->setStyleSheet(QStringLiteral("border: 1px solid palette(mid);"));
    iconRow->addWidget(m_iconPreview);
    m_iconLabel = new QLabel(QStringLiteral("не выбрана"), buttonBox);
    m_iconLabel->setWordWrap(true);
    iconRow->addWidget(m_iconLabel, 1);
    m_iconButton = new QPushButton(QStringLiteral("Выбрать..."), buttonBox);
    connect(m_iconButton, &QPushButton::clicked, this, &CustomToolbarsDialog::pickIcon);
    iconRow->addWidget(m_iconButton);
    form->addRow(QStringLiteral("Иконка:"), iconRow);
    listLayout->addWidget(buttonBox);
    rightLayout->addWidget(listBox, 1);
    split->addWidget(right);
    split->setSizes({220, 540});

    // Низ: «ОК», «Применить», «Отмена» одной ширины.
    auto *foot = new QHBoxLayout;
    foot->setSpacing(8);
    m_applyButton = new QPushButton(QStringLiteral("Применить"), this);
    connect(m_applyButton, &QPushButton::clicked, this, [this] { apply(false); });
    m_okButton = new QPushButton(QStringLiteral("ОК"), this);
    m_okButton->setDefault(true);
    connect(m_okButton, &QPushButton::clicked, this, [this] { apply(true); });
    m_cancelButton = new QPushButton(QStringLiteral("Отмена"), this);
    connect(m_cancelButton, &QPushButton::clicked, this, &QDialog::reject);
    int width = 0;
    for (QPushButton *button : {m_applyButton, m_okButton, m_cancelButton})
        width = qMax(width, button->minimumSizeHint().width());
    for (QPushButton *button : {m_applyButton, m_okButton, m_cancelButton})
        button->setFixedWidth(qMax(88, width));
    foot->addStretch(1);
    foot->addWidget(m_okButton);
    foot->addWidget(m_applyButton);
    foot->addWidget(m_cancelButton);
    root->addLayout(foot);

    refreshPanels();
    refreshButtons();
}

void CustomToolbarsDialog::refreshPanels()
{
    m_panelList->clear();
    for (const CustomToolbarPanel &panel : std::as_const(m_panels)) {
        const QString name = panel.name.isEmpty() ? QStringLiteral("Панель") : panel.name;
        new QListWidgetItem(QStringLiteral("%1 (%2)").arg(name).arg(panel.buttons.size()), m_panelList);
    }
    if (!m_panels.isEmpty()) {
        m_curPanel = qMax(0, qMin(m_curPanel, int(m_panels.size()) - 1));
        m_panelList->setCurrentRow(m_curPanel);
    }
}

void CustomToolbarsDialog::onPanelSelected()
{
    m_curPanel = m_panelList->currentRow();
    m_curButton = 0;
    refreshButtons();
}

void CustomToolbarsDialog::syncPanelSizeBox()
{
    int size = PanelIconSizeDefault;
    bool enabled = false;
    if (m_curPanel >= 0 && m_curPanel < m_panels.size()) {
        size = sanitizePanelIconSize(m_panels.at(m_curPanel).iconSize);
        enabled = true;
    }
    m_iconSize->blockSignals(true);
    m_iconSize->setValue(size);
    m_iconSize->setEnabled(enabled);
    m_iconSize->blockSignals(false);
}

void CustomToolbarsDialog::syncPanelShowName()
{
    bool show = true;
    bool enabled = false;
    if (m_curPanel >= 0 && m_curPanel < m_panels.size()) {
        show = m_panels.at(m_curPanel).showName;
        enabled = true;
    }
    m_showName->blockSignals(true);
    m_showName->setChecked(show);
    m_showName->setEnabled(enabled);
    m_showName->blockSignals(false);
}

void CustomToolbarsDialog::addPanelNamed(const QString &name)
{
    CustomToolbarPanel panel;
    panel.iid = newIid();
    panel.name = name.trimmed();
    m_panels.append(panel);
    m_curPanel = int(m_panels.size()) - 1;
    refreshPanels();
    refreshButtons();
}

void CustomToolbarsDialog::addPanel()
{
    bool ok = false;
    const QString name = QInputDialog::getText(this, QStringLiteral("Панель"), QStringLiteral("Название панели:"),
                                               QLineEdit::Normal, QString(), &ok);
    if (!ok || name.trimmed().isEmpty())
        return;
    addPanelNamed(name);
}

void CustomToolbarsDialog::renamePanel()
{
    if (m_panels.isEmpty() || m_curPanel < 0)
        return;
    bool ok = false;
    const QString name = QInputDialog::getText(this, QStringLiteral("Панель"), QStringLiteral("Название панели:"),
                                               QLineEdit::Normal, m_panels.at(m_curPanel).name, &ok);
    if (!ok || name.trimmed().isEmpty())
        return;
    m_panels[m_curPanel].name = name.trimmed();
    refreshPanels();
}

void CustomToolbarsDialog::deletePanel()
{
    if (m_panels.isEmpty() || m_curPanel < 0)
        return;
    if (QMessageBox::question(this, QStringLiteral("Панель"),
                              QStringLiteral("Удалить панель «%1»?").arg(m_panels.at(m_curPanel).name)) !=
        QMessageBox::Yes)
        return;
    m_panels.removeAt(m_curPanel);
    m_curPanel = qMax(0, m_curPanel - 1);
    refreshPanels();
    refreshButtons();
}

QList<CustomToolbarButton> *CustomToolbarsDialog::currentButtons()
{
    if (m_panels.isEmpty() || m_curPanel < 0 || m_curPanel >= m_panels.size())
        return nullptr;
    return &m_panels[m_curPanel].buttons;
}

void CustomToolbarsDialog::refreshButtons()
{
    m_buttonList->clear();
    QList<CustomToolbarButton> *buttons = currentButtons();
    if (buttons) {
        for (const CustomToolbarButton &button : std::as_const(*buttons)) {
            const bool exists = m_resolver ? m_resolver(button.taskIid).first : true;
            auto *item = new QListWidgetItem((button.name.isEmpty() ? QStringLiteral("?") : button.name) +
                                                 (exists ? QString() : QStringLiteral(" [!]")),
                                             m_buttonList);
            item->setIcon(icons::customIcon(button.icon));
        }
        if (!buttons->isEmpty()) {
            m_curButton = qMax(0, qMin(m_curButton, int(buttons->size()) - 1));
            m_buttonList->setCurrentRow(m_curButton);
        }
    }
    refreshForm();
    syncPanelSizeBox();
    syncPanelShowName();
}

void CustomToolbarsDialog::onButtonSelected()
{
    m_curButton = m_buttonList->currentRow();
    refreshForm();
}

void CustomToolbarsDialog::refreshForm()
{
    QList<CustomToolbarButton> *buttons = currentButtons();
    if (!buttons || m_curButton < 0 || m_curButton >= buttons->size()) {
        m_nameEdit->setText(QString());
        m_cmdLabel->setText(QStringLiteral("не выбрана"));
        m_iconLabel->setText(QStringLiteral("не выбрана"));
        m_iconPreview->setText(QStringLiteral("?"));
        for (QWidget *widget : {static_cast<QWidget *>(m_nameEdit), static_cast<QWidget *>(m_cmdButton),
                                static_cast<QWidget *>(m_iconButton)})
            widget->setEnabled(false);
        return;
    }
    for (QWidget *widget : {static_cast<QWidget *>(m_nameEdit), static_cast<QWidget *>(m_cmdButton),
                            static_cast<QWidget *>(m_iconButton)})
        widget->setEnabled(true);
    const CustomToolbarButton &button = buttons->at(m_curButton);
    if (m_nameEdit->text() != button.name)
        m_nameEdit->setText(button.name);
    const auto [exists, name] = m_resolver ? m_resolver(button.taskIid) : std::pair<bool, QString>{false, QString()};
    if (exists)
        m_cmdLabel->setText(name.isEmpty() ? QStringLiteral("?") : name);
    else if (!button.taskIid.isEmpty())
        m_cmdLabel->setText(QStringLiteral("команда удалена"));
    else
        m_cmdLabel->setText(QStringLiteral("не выбрана"));
    m_iconLabel->setText(button.icon.isEmpty() ? QStringLiteral("не выбрана") : button.icon);
    const QPixmap pm = icons::customIcon(button.icon).pixmap(QSize(32, 32));
    if (!pm.isNull())
        m_iconPreview->setPixmap(pm);
    else
        m_iconPreview->setText(QStringLiteral("?"));
}

void CustomToolbarsDialog::onNameEdited(const QString &text)
{
    QList<CustomToolbarButton> *buttons = currentButtons();
    if (buttons && m_curButton >= 0 && m_curButton < buttons->size()) {
        (*buttons)[m_curButton].name = text;
        // Строка списка обновляется без полной перестройки.
        if (QListWidgetItem *item = m_buttonList->item(m_curButton))
            item->setText(text.isEmpty() ? QStringLiteral("?") : text);
    }
}

void CustomToolbarsDialog::addButtonForTask(const QJsonObject &task)
{
    QList<CustomToolbarButton> *buttons = currentButtons();
    if (!buttons)
        return;
    buttons->append({newIid(), task.value(QStringLiteral("name")).toString(), task.value(QStringLiteral("iid")).toString(),
                     QString()});
    m_curButton = int(buttons->size()) - 1;
    refreshPanels();
    refreshButtons();
}

void CustomToolbarsDialog::setButtonIcon(const QString &spec)
{
    QList<CustomToolbarButton> *buttons = currentButtons();
    if (!buttons || m_curButton < 0 || m_curButton >= buttons->size())
        return;
    (*buttons)[m_curButton].icon = spec;
    refreshButtons();
}

void CustomToolbarsDialog::addButton()
{
    if (m_panels.isEmpty()) {
        QMessageBox::information(this, QStringLiteral("Панели"), QStringLiteral("Сначала создайте панель."));
        return;
    }
    CommandPickerDialog picker(m_commands ? m_commands() : QJsonArray(), this);
    if (picker.exec() != QDialog::Accepted || !picker.selected())
        return;
    addButtonForTask(*picker.selected());
}

void CustomToolbarsDialog::deleteButton()
{
    QList<CustomToolbarButton> *buttons = currentButtons();
    if (!buttons || buttons->isEmpty() || m_curButton < 0)
        return;
    buttons->removeAt(m_curButton);
    m_curButton = qMax(0, m_curButton - 1);
    refreshPanels();
    refreshButtons();
}

void CustomToolbarsDialog::moveButton(int delta)
{
    QList<CustomToolbarButton> *buttons = currentButtons();
    const int i = m_curButton;
    const int j = i + delta;
    if (!buttons || buttons->isEmpty() || i < 0 || j < 0 || j >= buttons->size())
        return;
    buttons->swapItemsAt(i, j);
    m_curButton = j;
    refreshButtons();
}

void CustomToolbarsDialog::pickCommand()
{
    QList<CustomToolbarButton> *buttons = currentButtons();
    if (!buttons || buttons->isEmpty() || m_curButton < 0)
        return;
    CommandPickerDialog picker(m_commands ? m_commands() : QJsonArray(), this);
    if (picker.exec() != QDialog::Accepted || !picker.selected())
        return;
    CustomToolbarButton &button = (*buttons)[m_curButton];
    button.taskIid = picker.selected()->value(QStringLiteral("iid")).toString();
    if (button.name.trimmed().isEmpty())
        button.name = picker.selected()->value(QStringLiteral("name")).toString();
    refreshButtons();
}

void CustomToolbarsDialog::pickIcon()
{
    QList<CustomToolbarButton> *buttons = currentButtons();
    if (!buttons || buttons->isEmpty() || m_curButton < 0)
        return;
    IconPickerDialog picker(buttons->at(m_curButton).icon, this);
    if (picker.exec() != QDialog::Accepted)
        return;
    (*buttons)[m_curButton].icon = picker.resultSpec();
    refreshButtons();
}

void CustomToolbarsDialog::apply(bool closeAfter)
{
    // У каждой кнопки должна быть команда.
    for (const CustomToolbarPanel &panel : std::as_const(m_panels)) {
        for (const CustomToolbarButton &button : panel.buttons) {
            if (button.taskIid.isEmpty()) {
                QMessageBox::warning(this, QStringLiteral("Панели"),
                                     QStringLiteral("Кнопка «%1» без команды.").arg(button.name.isEmpty() ? QStringLiteral("?") : button.name));
                // «ОК» с ошибкой окно не закрывает.
                return;
            }
        }
    }
    const QList<CustomToolbarPanel> panels = m_panels;
    m_connection->request("PUT", QStringLiteral("/custom-toolbar"), QJsonObject{{QStringLiteral("panels"), panelsToJson(panels)}},
                          {}, this, [this, panels, closeAfter](const ApiResult &result) {
                              if (!result.ok) {
                                  QMessageBox::warning(this, QStringLiteral("Панели"),
                                                       QStringLiteral("Не удалось сохранить:\n%1").arg(result.message));
                                  return;
                              }
                              emit applied(panels);
                              if (closeAfter)
                                  QDialog::accept();
                          });
}

} // namespace dno
