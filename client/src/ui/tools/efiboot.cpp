#include "ui/tools/efiboot.h"

#include "core/coreconnection.h"
#include "ui/common/hintlabel.h"
#include "ui/common/icons.h"
#include "ui/main/devicetree.h"
#include "ui/main/toolbars.h"

#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QCloseEvent>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QKeySequence>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QProgressBar>
#include <QPushButton>
#include <QSpinBox>
#include <QSplitter>
#include <QStandardItem>
#include <QToolBar>
#include <QTimer>
#include <QToolButton>
#include <QTreeWidget>
#include <QUuid>
#include <QVBoxLayout>

#include <algorithm>

namespace dno {

namespace {

QString str(const QJsonObject &object, const char *key)
{
    return object.value(QLatin1String(key)).toString();
}

QString sizeText(qint64 value)
{
    constexpr double gib = 1024.0 * 1024.0 * 1024.0;
    constexpr qint64 mib = 1024 * 1024;
    if (value >= qint64(gib))
        return QStringLiteral("%1 ГиБ").arg(QString::number(value / gib, 'f', 1).replace(QLatin1Char('.'), QLatin1Char(',')));
    if (value >= mib)
        return QStringLiteral("%1 МиБ").arg(value / mib);
    return QStringLiteral("%1 КиБ").arg(std::max<qint64>(1, value / 1024));
}

// Путь файла на разделе EFI: обратная косая, от корня раздела.
QString normalizeFile(QString text)
{
    text = text.trimmed().replace(QLatin1Char('/'), QLatin1Char('\\'));
    if (!text.isEmpty() && !text.startsWith(QLatin1Char('\\')))
        text.prepend(QLatin1Char('\\'));
    while (text.contains(QStringLiteral("\\\\")))
        text.replace(QStringLiteral("\\\\"), QStringLiteral("\\"));
    return text;
}

QJsonObject espOf(const QJsonObject &efi, const QString &device)
{
    for (const QJsonValue &value : efi.value(QStringLiteral("esps")).toArray()) {
        if (str(value.toObject(), "device") == device)
            return value.toObject();
    }
    return {};
}

// Есть ли файл на разделе: 1 - есть, 0 - нет, -1 - неизвестно (раздел не прочитан). FAT не различает регистр.
int fileState(const QJsonObject &esp, const QString &file)
{
    if (esp.isEmpty() || !str(esp, "error").isEmpty() || esp.value(QStringLiteral("truncated")).toBool())
        return -1;
    const QString wanted = normalizeFile(file);
    for (const QJsonValue &value : esp.value(QStringLiteral("files")).toArray()) {
        if (str(value.toObject(), "path").compare(wanted, Qt::CaseInsensitive) == 0)
            return 1;
    }
    return 0;
}

QString espText(const QJsonObject &esp)
{
    QStringList parts{sizeText(qint64(esp.value(QStringLiteral("size")).toDouble()))};
    const QStringList mounts = esp.value(QStringLiteral("mountpoints")).toVariant().toStringList();
    if (!mounts.isEmpty())
        parts.append(mounts.join(QStringLiteral(", ")));
    if (!str(esp, "label").isEmpty())
        parts.append(QStringLiteral("метка %1").arg(str(esp, "label")));
    if (!esp.value(QStringLiteral("esp")).toBool())
        parts.append(QStringLiteral("тип раздела не EFI"));
    if (!str(esp, "error").isEmpty())
        parts.append(str(esp, "error"));
    return QStringLiteral("%1 (%2)").arg(str(esp, "device"), parts.join(QStringLiteral(", ")));
}

const QString titleText = QStringLiteral("Загрузка EFI");

void collectNames(const QJsonArray &nodes, QHash<QString, QString> &names)
{
    for (const QJsonValue &value : nodes) {
        const QJsonObject node = value.toObject();
        if (str(node, "kind") == QLatin1String("host")) {
            const QJsonObject host = node.value(QStringLiteral("host")).toObject();
            const QString name = str(host, "name");
            names.insert(str(host, "iid"), name.isEmpty() ? str(host, "host") : name);
        } else {
            collectNames(node.value(QStringLiteral("children")).toArray(), names);
        }
    }
}

// Обзор файлов раздела EFI: дерево папок и файлов, двойной щелчок по файлу - выбор.
class EfiFileBrowser : public QDialog
{
public:
    EfiFileBrowser(const QJsonObject &esp, const QString &current, QWidget *parent)
        : QDialog(parent), m_esp(esp), m_file(normalizeFile(current))
    {
        setWindowTitle(QStringLiteral("Файл на %1").arg(str(esp, "device")));
        resize(560, 480);
        auto *layout = new QVBoxLayout(this);
        m_tree = new QTreeWidget;
        m_tree->setColumnCount(2);
        m_tree->setHeaderLabels({QStringLiteral("Имя"), QStringLiteral("Размер")});
        m_tree->setUniformRowHeights(true);
        m_tree->header()->setStretchLastSection(false);
        m_tree->header()->setSectionResizeMode(0, QHeaderView::Stretch);
        layout->addWidget(m_tree, 1);
        m_onlyEfi = new QCheckBox(QStringLiteral("Только файлы загрузчиков (*.efi)"));
        m_onlyEfi->setChecked(true);
        layout->addWidget(m_onlyEfi);
        QStringList notes;
        if (!str(esp, "error").isEmpty())
            notes.append(str(esp, "error"));
        if (esp.value(QStringLiteral("truncated")).toBool())
            notes.append(QStringLiteral("На разделе слишком много файлов: показана только часть"));
        if (!notes.isEmpty()) {
            auto *note = new HintLabel(notes.join(QLatin1Char('\n')));
            note->setWordWrap(true);
            layout->addWidget(note);
        }
        auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
        m_ok = buttons->button(QDialogButtonBox::Ok);
        m_ok->setText(QStringLiteral("Выбрать"));
        layout->addWidget(buttons);
        connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
        connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
        connect(m_onlyEfi, &QCheckBox::toggled, this, [this] { fill(); });
        connect(m_tree, &QTreeWidget::currentItemChanged, this, [this](QTreeWidgetItem *item) {
            const QString path = item ? item->data(0, Qt::UserRole).toString() : QString();
            if (!path.isEmpty())
                m_file = path;
            m_ok->setEnabled(!path.isEmpty());
        });
        connect(m_tree, &QTreeWidget::itemDoubleClicked, this, [this](QTreeWidgetItem *item) {
            if (!item->data(0, Qt::UserRole).toString().isEmpty())
                accept();
        });
        fill();
    }

    QString file() const { return m_file; }

private:
    void fill()
    {
        const QString keep = m_file;
        m_tree->clear();
        QHash<QString, QTreeWidgetItem *> folders;
        QTreeWidgetItem *current = nullptr;
        for (const QJsonValue &value : m_esp.value(QStringLiteral("files")).toArray()) {
            const QJsonObject item = value.toObject();
            const QString path = str(item, "path");
            const QStringList parts = path.split(QLatin1Char('\\'), Qt::SkipEmptyParts);
            if (parts.isEmpty())
                continue;
            if (m_onlyEfi->isChecked() && !parts.last().endsWith(QStringLiteral(".efi"), Qt::CaseInsensitive))
                continue;
            QTreeWidgetItem *parent = nullptr;
            QString key;
            for (int index = 0; index + 1 < parts.size(); ++index) {
                key += QLatin1Char('\\') + parts.at(index).toLower();
                QTreeWidgetItem *folder = folders.value(key);
                if (!folder) {
                    folder = parent ? new QTreeWidgetItem(parent) : new QTreeWidgetItem(m_tree);
                    folder->setText(0, parts.at(index));
                    folder->setIcon(0, icons::icon(QStringLiteral("menu_folder")));
                    folders.insert(key, folder);
                }
                parent = folder;
            }
            auto *file = parent ? new QTreeWidgetItem(parent) : new QTreeWidgetItem(m_tree);
            file->setText(0, parts.last());
            file->setText(1, sizeText(qint64(item.value(QStringLiteral("size")).toDouble())));
            file->setTextAlignment(1, Qt::AlignRight | Qt::AlignVCenter);
            file->setIcon(0, icons::icon(QStringLiteral("menu_file")));
            file->setData(0, Qt::UserRole, path);
            if (path.compare(keep, Qt::CaseInsensitive) == 0)
                current = file;
        }
        m_tree->expandAll();
        m_tree->resizeColumnToContents(1);
        if (current) {
            m_tree->setCurrentItem(current);
            m_tree->scrollToItem(current);
        }
        m_file = keep;
        m_ok->setEnabled(current != nullptr);
    }

    QJsonObject m_esp;
    QString m_file;
    QTreeWidget *m_tree = nullptr;
    QCheckBox *m_onlyEfi = nullptr;
    QPushButton *m_ok = nullptr;
};

// Запись загрузки: название, раздел EFI, файл загрузчика (обзор файлов раздела), параметры.
class EfiEntryDialog : public QDialog
{
public:
    EfiEntryDialog(const QString &title, const QJsonObject &efi, const QJsonObject &entry, bool binaryArgs,
                   QWidget *parent)
        : QDialog(parent), m_efi(efi), m_binary(binaryArgs)
    {
        setWindowTitle(title);
        setMinimumWidth(560);
        auto *layout = new QVBoxLayout(this);
        auto *form = new QFormLayout;
        m_label = new QLineEdit(str(entry, "label"));
        m_label->setMaxLength(100);
        m_esp = new QComboBox;
        const QString device = str(entry, "device");
        if (device.isEmpty() || espOf(efi, device).isEmpty())
            m_esp->addItem(device.isEmpty() ? QStringLiteral("Выберите раздел EFI") : device, QString());
        for (const QJsonValue &value : efi.value(QStringLiteral("esps")).toArray())
            m_esp->addItem(espText(value.toObject()), str(value.toObject(), "device"));
        const int index = m_esp->findData(device);
        m_esp->setCurrentIndex(index >= 0 ? index : 0);
        m_file = new QLineEdit(str(entry, "file"));
        m_file->setPlaceholderText(QStringLiteral("\\EFI\\<папка>\\<загрузчик>.efi"));
        auto *browse = new QPushButton(QStringLiteral("Обзор…"));
        auto *fileRow = new QHBoxLayout;
        fileRow->addWidget(m_file, 1);
        fileRow->addWidget(browse);
        m_args = new QLineEdit(binaryArgs ? QString() : str(entry, "args"));
        m_args->setPlaceholderText(binaryArgs ? QStringLiteral("двоичные данные записи (не меняются)")
                                              : QStringLiteral("необязательно"));
        m_args->setEnabled(!binaryArgs);
        form->addRow(QStringLiteral("Название:"), m_label);
        form->addRow(QStringLiteral("Раздел EFI:"), m_esp);
        form->addRow(QStringLiteral("Файл:"), fileRow);
        form->addRow(QStringLiteral("Параметры загрузчика:"), m_args);
        layout->addLayout(form);
        m_note = new HintLabel;
        m_note->setWordWrap(true);
        layout->addWidget(m_note);
        auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
        m_ok = buttons->button(QDialogButtonBox::Ok);
        layout->addWidget(buttons);
        connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
        connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
        connect(browse, &QPushButton::clicked, this, [this] {
            const QJsonObject esp = espOf(m_efi, m_esp->currentData().toString());
            if (esp.isEmpty()) {
                QMessageBox::information(this, windowTitle(), QStringLiteral("Сначала выберите раздел EFI."));
                return;
            }
            EfiFileBrowser browser(esp, m_file->text(), this);
            if (browser.exec() == QDialog::Accepted) {
                m_file->setText(browser.file());
                // Название новой записи по папке загрузчика: \EFI\rosa\shimx64.efi -> rosa.
                const QStringList parts = browser.file().split(QLatin1Char('\\'), Qt::SkipEmptyParts);
                if (m_label->text().trimmed().isEmpty() && parts.size() >= 3)
                    m_label->setText(parts.at(parts.size() - 2));
            }
        });
        connect(m_label, &QLineEdit::textChanged, this, [this] { check(); });
        connect(m_file, &QLineEdit::textChanged, this, [this] { check(); });
        connect(m_args, &QLineEdit::textChanged, this, [this] { check(); });
        connect(m_esp, &QComboBox::currentIndexChanged, this, [this] { check(); });
        check();
    }

    QString label() const { return m_label->text().trimmed(); }
    QString device() const { return m_esp->currentData().toString(); }
    QString file() const { return normalizeFile(m_file->text()); }
    QString args() const { return m_args->text().trimmed(); }

private:
    void check()
    {
        QStringList notes;
        bool ok = !label().isEmpty() && !device().isEmpty() && file().size() > 1;
        const QJsonObject esp = espOf(m_efi, device());
        if (!esp.isEmpty() && str(esp, "fstype") != QLatin1String("vfat")) {
            notes.append(QStringLiteral("На разделе нет ФС FAT: прошивка не прочитает файл."));
            ok = false;
        }
        if (!m_binary) {
            for (const QChar ch : m_args->text()) {
                if (ch.unicode() < 0x20 || ch.unicode() > 0x7e) {
                    notes.append(QStringLiteral("Параметры загрузчика - только латинские буквы, цифры и знаки."));
                    ok = false;
                    break;
                }
            }
        }
        if (ok && fileState(esp, file()) == 0)
            notes.append(QStringLiteral("Файла %1 нет на разделе %2: запись не загрузится.").arg(file(), device()));
        if (notes.isEmpty())
            notes.append(QStringLiteral("Прошивка запускает файл с выбранного раздела; параметры передаются загрузчику."));
        m_note->setText(notes.join(QLatin1Char('\n')));
        m_ok->setEnabled(ok);
    }

    QJsonObject m_efi;
    bool m_binary = false;
    QLineEdit *m_label = nullptr;
    QComboBox *m_esp = nullptr;
    QLineEdit *m_file = nullptr;
    QLineEdit *m_args = nullptr;
    HintLabel *m_note = nullptr;
    QPushButton *m_ok = nullptr;
};

} // namespace

EfiBootDialog::EfiBootDialog(CoreConnection *connection, const QString &iid, const QString &hostName, QWidget *parent)
    : QDialog(parent), m_connection(connection), m_iid(iid), m_hostName(hostName)
{
    setWindowTitle(QStringLiteral("%1 - %2").arg(titleText, hostName));
    resize(980, 560);
    build(nullptr);
}

EfiBootDialog::EfiBootDialog(CoreConnection *connection, const QJsonArray &tree, QWidget *parent)
    : QDialog(parent), m_connection(connection)
{
    setWindowTitle(titleText);
    setMinimumSize(820, 540);
    resize(1220, 780);
    collectNames(tree, m_names);
    build(&tree);
}

void EfiBootDialog::build(const QJsonArray *tree)
{
    setSizeGripEnabled(true);
    auto *outer = new QVBoxLayout(this);
    auto *right = new QWidget;
    auto *layout = new QVBoxLayout(right);
    layout->setContentsMargins(0, 0, 0, 0);
    if (tree) {
        auto *intro = new HintLabel(QStringLiteral(
            "Отметьте хост в дереве: его записи загрузки UEFI читаются по SSH. Изменения копятся в окне и выполняются "
            "на хосте только по «Применить»."));
        intro->setWordWrap(true);
        outer->addWidget(intro);
        auto *split = new QSplitter(Qt::Horizontal);
        auto *left = new QWidget;
        auto *leftLayout = new QVBoxLayout(left);
        leftLayout->setContentsMargins(0, 0, 0, 0);
        m_search = new QLineEdit;
        m_search->setPlaceholderText(QStringLiteral("Поиск хоста"));
        m_search->setClearButtonEnabled(true);
        m_hosts = new DeviceTreeView;
        m_hosts->setReadOnly(true);
        m_hosts->setSingleCheck(true);
        m_hosts->loadSnapshot(*tree);
        leftLayout->addWidget(m_search);
        leftLayout->addWidget(m_hosts, 1);
        connect(m_search, &QLineEdit::textChanged, m_hosts, &DeviceTreeView::applyFilter);
        split->addWidget(left);
        split->addWidget(right);
        split->setStretchFactor(0, 0);
        split->setStretchFactor(1, 1);
        split->setSizes({260, 960});
        outer->addWidget(split, 1);
        m_hostTimer = new QTimer(this);
        m_hostTimer->setSingleShot(true);
        m_hostTimer->setInterval(300);
        connect(m_hostTimer, &QTimer::timeout, this, &EfiBootDialog::hostChanged);
        connect(m_hosts, &DeviceTreeView::checkedChanged, this, [this] {
            if (!m_syncing && m_hosts->singleCheckedIid() != m_iid)
                m_hostTimer->start();
        });
    } else {
        outer->addWidget(right, 1);
    }

    auto *head = new QHBoxLayout;
    m_title = new QLabel;
    QFont bold = m_title->font();
    bold.setBold(true);
    m_title->setFont(bold);
    head->addWidget(m_title);
    auto *refresh = new QToolButton;
    refresh->setDefaultAction(makeAction(RefreshAction, QStringLiteral("Обновить"), "menu_refresh",
                                         QStringLiteral("Прочитать записи загрузки хоста заново")));
    refresh->setAutoRaise(true);
    refresh->setIconSize(QSize(16, 16));
    head->addWidget(refresh);
    head->addStretch(1);
    m_progress = new QProgressBar;
    m_progress->setRange(0, 0);
    m_progress->setMaximumWidth(160);
    m_progress->setTextVisible(false);
    m_progress->hide();
    head->addWidget(m_progress);
    layout->addLayout(head);
    m_current = new QLabel;
    layout->addWidget(m_current);
    m_hint = new HintLabel;
    m_hint->setWordWrap(true);
    layout->addWidget(m_hint);

    // Панель как у главного окна (значки 32x32, только значки: подписи - в подсказках).
    m_toolbar = new BaseToolbar;
    m_toolbar->addAction(makeAction(CreateAction, QStringLiteral("Создать…"), "menu_new_file",
                                    QStringLiteral("Новая запись: раздел EFI и файл загрузчика на нём")));
    m_toolbar->addAction(makeAction(EditAction, QStringLiteral("Изменить…"), "menu_edit_file",
                                    QStringLiteral("Название, раздел, файл и параметры записи")));
    m_toolbar->addAction(makeAction(DeleteAction, QStringLiteral("Удалить"), "menu_delete",
                                    QStringLiteral("Удалить запись из NVRAM")));
    m_toolbar->addSeparator();
    QAction *up = makeAction(UpAction, QStringLiteral("Выше"), "menu_up", QStringLiteral("Раньше в порядке загрузки (Ctrl+Вверх)"));
    up->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_Up));
    QAction *down = makeAction(DownAction, QStringLiteral("Ниже"), "menu_down", QStringLiteral("Позже в порядке загрузки (Ctrl+Вниз)"));
    down->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_Down));
    m_toolbar->addAction(up);
    m_toolbar->addAction(down);
    m_toolbar->addSeparator();
    // Флажки записи - пунктами меню кнопки «Параметры записи» (без значков: значок заменил бы галочку).
    QAction *next = makeAction(NextAction, QStringLiteral("Следующая загрузка"), "",
                               QStringLiteral("Загрузиться с записи один раз при следующем включении (BootNext)"));
    next->setCheckable(true);
    QAction *order = makeAction(OrderAction, QStringLiteral("В порядке загрузки"), "",
                                QStringLiteral("Запись участвует в порядке загрузки (BootOrder)"));
    order->setCheckable(true);
    auto *options = new QMenu(this);
    options->setToolTipsVisible(true);
    options->addAction(order);
    options->addAction(next);
    m_optionsButton = new QAction(QStringLiteral("Параметры записи"), this);
    m_optionsButton->setIcon(icons::icon(QStringLiteral("menu_settings")));
    m_optionsButton->setProperty("dnoIconKey", QStringLiteral("menu_settings"));
    m_optionsButton->setToolTip(QStringLiteral("Параметры записи: порядок загрузки и следующая загрузка"));
    m_optionsButton->setMenu(options);
    m_toolbar->addAction(m_optionsButton);
    if (auto *tool = qobject_cast<QToolButton *>(m_toolbar->widgetForAction(m_optionsButton)))
        tool->setPopupMode(QToolButton::InstantPopup);
    m_toolbar->addSeparator();
    m_toolbar->addAction(makeAction(RebuildAction, QStringLiteral("Восстановить записи"), "snapshot_restore",
                                    QStringLiteral("Найти загрузчики на разделах EFI: исправить записи, которые ведут на "
                                                   "отсутствующий раздел или файл, и добавить записи для загрузчиков без них")));
    // «Сбросить» и «Применить» - у правого края панели.
    auto *spacer = new QWidget;
    spacer->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    m_toolbar->addWidget(spacer);
    m_toolbar->addAction(makeAction(ResetAction, QStringLiteral("Сбросить"), "ve_undo",
                                    QStringLiteral("Вернуть записи, как на хосте")));
    // «Применить» - с подписью: своя кнопка, панель не переводит её в «только значки».
    auto *apply = new QToolButton;
    apply->setDefaultAction(makeAction(ApplyAction, QStringLiteral("Применить"), "result_success",
                                       QStringLiteral("Записать изменения в NVRAM хоста")));
    apply->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    // Стиль панели ограничивает кнопки шириной значка: подписи нужна своя ширина.
    apply->setStyleSheet(QStringLiteral("QToolButton { max-width: 1000px; padding: 0 6px; }"));
    apply->setIconSize(m_toolbar->iconSize());
    apply->setAutoRaise(true);
    connect(m_toolbar, &QToolBar::iconSizeChanged, apply, &QToolButton::setIconSize);
    m_toolbar->addWidget(apply);
    layout->addWidget(m_toolbar);

    m_table = new QTreeWidget;
    m_table->setColumnCount(ColumnCount);
    m_table->setHeaderLabels({QStringLiteral("Запись"), QStringLiteral("Номер"), QStringLiteral("Файл"),
                              QStringLiteral("Раздел"), QStringLiteral("Состояние")});
    m_table->setRootIsDecorated(false);
    m_table->setUniformRowHeights(true);
    m_table->setAlternatingRowColors(true);
    m_table->setContextMenuPolicy(Qt::CustomContextMenu);
    m_table->header()->setStretchLastSection(true);
    m_table->setColumnWidth(NameColumn, 220);
    m_table->setColumnWidth(NumberColumn, 80);
    m_table->setColumnWidth(FileColumn, 280);
    m_table->setColumnWidth(PartitionColumn, 120);
    layout->addWidget(m_table, 1);
    connect(m_table, &QTreeWidget::currentItemChanged, this, [this] {
        if (!m_syncing)
            updateActions();
    });
    connect(m_table, &QTreeWidget::itemChanged, this, [this](QTreeWidgetItem *item, int column) {
        if (m_syncing || column != NameColumn)
            return;
        const int index = indexOf(item->data(NameColumn, KeyRole).toString());
        if (index < 0)
            return;
        QJsonObject entry = m_entries.at(index).toObject();
        const bool active = item->checkState(NameColumn) == Qt::Checked;
        if (entry.value(QStringLiteral("active")).toBool() == active)
            return;
        entry.insert(QStringLiteral("active"), active);
        m_entries.replace(index, entry);
        // Строка перерисовывается после сигнала: дерево не меняют из его же обработчика.
        QTimer::singleShot(0, this, [this] { rebuildTable(); });
    });
    connect(m_table, &QTreeWidget::itemDoubleClicked, this, [this] {
        if (action(EditAction)->isEnabled())
            editEntry();
    });
    connect(m_table, &QWidget::customContextMenuRequested, this, [this](const QPoint &pos) {
        QMenu menu(this);
        for (Action id : {EditAction, DeleteAction, UpAction, DownAction, NextAction, OrderAction}) {
            if (id == UpAction || id == NextAction)
                menu.addSeparator();
            menu.addAction(action(id));
        }
        menu.exec(m_table->viewport()->mapToGlobal(pos));
    });

    auto *bottom = new QHBoxLayout;
    // Подпись и поле задержки - вплотную и своей ширины: строку состояния встроенного окна забирает
    // владелец, и без растяжки после поля они делили бы всю ширину строки.
    auto *timeoutLabel = new QLabel(QStringLiteral("&Задержка меню прошивки:"));
    timeoutLabel->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Preferred);
    bottom->addWidget(timeoutLabel);
    m_timeout = new QSpinBox;
    m_timeout->setRange(0, 65535);
    m_timeout->setSuffix(QStringLiteral(" с"));
    m_timeout->setEnabled(false);
    m_timeout->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    timeoutLabel->setBuddy(m_timeout);
    bottom->addWidget(m_timeout);
    m_status = new QLabel;
    m_status->setTextInteractionFlags(Qt::TextSelectableByMouse);
    bottom->addWidget(m_status, 1);
    bottom->addStretch(0);
    auto *close = new QPushButton(QStringLiteral("Закрыть"));
    connect(close, &QPushButton::clicked, this, &EfiBootDialog::reject);
    bottom->addWidget(close);
    m_closeButton = close;
    layout->addLayout(bottom);
    connect(m_timeout, &QSpinBox::valueChanged, this, [this] {
        if (!m_syncing)
            updateActions();
    });

    connect(action(CreateAction), &QAction::triggered, this, &EfiBootDialog::createEntry);
    connect(action(EditAction), &QAction::triggered, this, &EfiBootDialog::editEntry);
    connect(action(DeleteAction), &QAction::triggered, this, &EfiBootDialog::deleteSelected);
    connect(up, &QAction::triggered, this, [this] { moveSelected(-1); });
    connect(down, &QAction::triggered, this, [this] { moveSelected(1); });
    connect(next, &QAction::triggered, this, &EfiBootDialog::toggleNext);
    connect(order, &QAction::triggered, this, &EfiBootDialog::toggleOrder);
    connect(action(RebuildAction), &QAction::triggered, this, &EfiBootDialog::rebuildEntries);
    connect(action(ResetAction), &QAction::triggered, this, &EfiBootDialog::resetChanges);
    connect(action(ApplyAction), &QAction::triggered, this, &EfiBootDialog::applyChanges);
    connect(action(RefreshAction), &QAction::triggered, this, [this] {
        if (isDirty()
            && QMessageBox::question(this, windowTitle(), QStringLiteral("Сбросить изменения и прочитать записи заново?"),
                                     QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes)
            return;
        startInspect();
    });
    rebuildTable();
}

QAction *EfiBootDialog::makeAction(Action id, const QString &text, const char *icon, const QString &tip)
{
    auto *item = new QAction(text, this);
    if (icon && *icon) {
        item->setIcon(icons::icon(QLatin1String(icon)));
        item->setProperty("dnoIconKey", QLatin1String(icon));
    }
    item->setToolTip(tip);
    item->setProperty("dnoBaseTip", tip);
    m_actions.insert(id, item);
    return item;
}

void EfiBootDialog::setEmbedded()
{
    setWindowFlags(Qt::Widget);
    setWindowState(Qt::WindowNoState);
    setSizeGripEnabled(false);
    if (layout())
        layout()->setContentsMargins(0, 0, 0, 0);
    // QDialog::showEvent иначе двигает виджет, как окно, к центру родителя.
    setAttribute(Qt::WA_Moved);
    // Минимальный размер задаёт окно-владелец.
    setMinimumSize(0, 0);
    m_closeButton->hide();
}

void EfiBootDialog::hostChanged()
{
    const QString iid = m_hosts ? m_hosts->singleCheckedIid() : QString();
    if (iid == m_iid)
        return;
    if (isRunning()) {
        // Работа с прежним хостом идёт: выбор применится после неё.
        m_hostTimer->start();
        return;
    }
    if (isDirty()
        && QMessageBox::question(this, windowTitle(),
                                 QStringLiteral("Изменения записей прежнего хоста не применены. Отказаться от них и открыть "
                                                "другой хост?"),
                                 QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes) {
        m_syncing = true;
        if (QStandardItem *item = m_hosts->hostItem(m_iid))
            item->setCheckState(Qt::Checked);
        m_syncing = false;
        return;
    }
    m_iid = iid;
    m_hostName = m_names.value(iid, iid);
    setWindowTitle(iid.isEmpty() ? titleText : QStringLiteral("%1 - %2").arg(titleText, m_hostName));
    m_efi = {};
    m_fingerprint.clear();
    m_entries = {};
    m_next.clear();
    m_initial = {};
    m_status->clear();
    rebuildTable();
    if (!iid.isEmpty())
        startInspect();
}

// --- Данные ----------------------------------------------------------------------------------

void EfiBootDialog::applyEfi(const QJsonObject &efi, const QString &fingerprint)
{
    m_efi = efi;
    m_fingerprint = fingerprint;
    const QStringList order = efi.value(QStringLiteral("order")).toVariant().toStringList();
    QList<QJsonObject> listed;
    QList<QJsonObject> rest;
    for (const QJsonValue &value : efi.value(QStringLiteral("entries")).toArray()) {
        const QJsonObject source = value.toObject();
        const QString num = str(source, "num");
        const QJsonObject entry{{QStringLiteral("key"), num}, {QStringLiteral("num"), num},
                                {QStringLiteral("label"), str(source, "label")}, {QStringLiteral("device"), str(source, "device")},
                                {QStringLiteral("file"), str(source, "file")}, {QStringLiteral("args"), str(source, "args")},
                                {QStringLiteral("active"), source.value(QStringLiteral("active")).toBool()},
                                {QStringLiteral("in_order"), order.contains(num)}};
        (order.contains(num) ? listed : rest).append(entry);
    }
    std::sort(listed.begin(), listed.end(), [&order](const QJsonObject &a, const QJsonObject &b) {
        return order.indexOf(str(a, "num")) < order.indexOf(str(b, "num"));
    });
    m_entries = {};
    for (const QJsonObject &entry : std::as_const(listed) + rest)
        m_entries.append(entry);
    m_next = str(efi, "next");
    m_syncing = true;
    const QJsonValue timeout = efi.value(QStringLiteral("timeout"));
    m_timeout->setValue(timeout.isDouble() ? timeout.toInt() : 0);
    m_syncing = false;
    m_initial = desired();
    rebuildTable();
}

QJsonObject EfiBootDialog::desired() const
{
    const QJsonValue timeout = m_efi.value(QStringLiteral("timeout"));
    return {{QStringLiteral("entries"), m_entries}, {QStringLiteral("next"), m_next},
            {QStringLiteral("timeout"), timeout.isDouble() ? QJsonValue(m_timeout->value()) : QJsonValue(QJsonValue::Null)}};
}

bool EfiBootDialog::isDirty() const
{
    return !m_efi.isEmpty() && desired() != m_initial;
}

void EfiBootDialog::setEntries(const QJsonArray &entries)
{
    m_entries = entries;
    if (indexOf(m_next) < 0)
        m_next.clear();
    rebuildTable();
}

int EfiBootDialog::indexOf(const QString &key) const
{
    if (key.isEmpty())
        return -1;
    for (int index = 0; index < m_entries.size(); ++index) {
        if (str(m_entries.at(index).toObject(), "key") == key)
            return index;
    }
    return -1;
}

QJsonObject EfiBootDialog::original(const QString &num) const
{
    if (num.isEmpty())
        return {};
    for (const QJsonValue &value : m_efi.value(QStringLiteral("entries")).toArray()) {
        if (str(value.toObject(), "num") == num)
            return value.toObject();
    }
    return {};
}

QString EfiBootDialog::nextKey()
{
    QString key;
    do {
        key = QStringLiteral("n%1").arg(m_newId++);
    } while (indexOf(key) >= 0);
    return key;
}

// --- Вид -------------------------------------------------------------------------------------

void EfiBootDialog::rebuildTable()
{
    const QString hostname = str(m_efi, "hostname");
    m_title->setText(m_iid.isEmpty() ? QStringLiteral("Хост не выбран")
                     : hostname.isEmpty() || hostname == m_hostName ? QStringLiteral("Хост: %1").arg(m_hostName)
                                                                    : QStringLiteral("Хост: %1 (%2)").arg(m_hostName, hostname));
    const QJsonObject current = original(str(m_efi, "current"));
    m_current->setText(current.isEmpty() ? QString()
                                         : QStringLiteral("Система загружена с записи Boot%1 «%2»")
                                               .arg(str(current, "num"), str(current, "label")));
    m_current->setVisible(!current.isEmpty());
    const bool supported = m_efi.value(QStringLiteral("supported")).toBool();
    QString hint;
    if (m_iid.isEmpty())
        hint = QStringLiteral("Отметьте хост в дереве слева");
    else if (m_efi.isEmpty())
        hint = isRunning() ? QStringLiteral("Чтение записей загрузки…") : QStringLiteral("Записи не прочитаны");
    else if (!supported)
        hint = str(m_efi, "reason");
    else if (!m_efi.value(QStringLiteral("writable")).toBool())
        hint = str(m_efi, "write_reason");
    else
        hint = QStringLiteral("Порядок загрузки - порядок строк сверху вниз, отметка - запись включена. Изменения "
                              "выполняются на хосте только по «Применить».");
    m_hint->setText(hint);

    const QString selected = currentKey();
    m_syncing = true;
    m_table->clear();
    const QColor muted = HintLabel::hintColor(palette());
    QTreeWidgetItem *currentItem = nullptr;
    for (const QJsonValue &value : std::as_const(m_entries)) {
        const QJsonObject entry = value.toObject();
        const QString key = str(entry, "key");
        const QString num = str(entry, "num");
        const QJsonObject source = original(num);
        const bool other = !source.isEmpty() && str(source, "kind") != QLatin1String("file");
        const QString device = str(entry, "device");
        const QString file = str(entry, "file");
        auto *item = new QTreeWidgetItem(m_table);
        item->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable | Qt::ItemIsUserCheckable);
        item->setData(NameColumn, KeyRole, key);
        item->setText(NameColumn, str(entry, "label"));
        item->setCheckState(NameColumn, entry.value(QStringLiteral("active")).toBool() ? Qt::Checked : Qt::Unchecked);
        item->setText(NumberColumn, num.isEmpty() ? QStringLiteral("новая") : QStringLiteral("Boot%1").arg(num));
        item->setText(FileColumn, other ? str(source, "path_text") : file);
        QStringList state;
        bool problem = false;
        if (!num.isEmpty() && num == str(m_efi, "current"))
            state.append(QStringLiteral("текущая загрузка"));
        if (key == m_next)
            state.append(QStringLiteral("следующая загрузка"));
        if (!entry.value(QStringLiteral("in_order")).toBool())
            state.append(QStringLiteral("вне порядка загрузки"));
        if (!entry.value(QStringLiteral("active")).toBool())
            state.append(QStringLiteral("отключена"));
        if (!other) {
            const QJsonObject esp = espOf(m_efi, device);
            if (device.isEmpty()) {
                const QJsonObject hd = source.value(QStringLiteral("hd")).toObject();
                item->setText(PartitionColumn, QStringLiteral("нет на хосте"));
                item->setToolTip(PartitionColumn, QStringLiteral("Раздел %1 (номер %2) не найден на дисках хоста")
                                                      .arg(str(hd, "signature"))
                                                      .arg(hd.value(QStringLiteral("number")).toInt()));
                state.append(QStringLiteral("раздела нет на хосте"));
                problem = true;
            } else {
                item->setText(PartitionColumn, device);
                item->setToolTip(PartitionColumn, esp.isEmpty() ? device : espText(esp));
                if (fileState(esp, file) == 0) {
                    state.append(QStringLiteral("файла нет на разделе"));
                    problem = true;
                }
            }
        }
        if (num.isEmpty()) {
            state.append(QStringLiteral("новая"));
        } else if (!source.isEmpty()
                   && (str(entry, "label") != str(source, "label") || str(entry, "args") != str(source, "args")
                       || (!other && (device != str(source, "device")
                                      || file.compare(str(source, "file"), Qt::CaseInsensitive) != 0)))) {
            state.append(QStringLiteral("изменена"));
        }
        item->setText(StateColumn, state.join(QStringLiteral(", ")));
        if (problem)
            item->setIcon(StateColumn, icons::icon(QStringLiteral("result_warning")));
        QStringList tip{QStringLiteral("%1 «%2»").arg(item->text(NumberColumn), str(entry, "label"))};
        if (!source.isEmpty())
            tip.append(str(source, "path_text"));
        else
            tip.append(QStringLiteral("%1 на %2").arg(file, device));
        if (!str(entry, "args").isEmpty())
            tip.append(QStringLiteral("Параметры: %1").arg(str(entry, "args")));
        if (other)
            tip.append(str(source, "edit_reason"));
        for (int column = 0; column < ColumnCount; ++column) {
            if (item->toolTip(column).isEmpty())
                item->setToolTip(column, tip.join(QLatin1Char('\n')));
        }
        if (state.contains(QStringLiteral("новая")) || state.contains(QStringLiteral("изменена"))) {
            QFont italic = item->font(NameColumn);
            italic.setItalic(true);
            for (int column = 0; column < ColumnCount; ++column)
                item->setFont(column, italic);
        }
        if (!entry.value(QStringLiteral("active")).toBool() || !entry.value(QStringLiteral("in_order")).toBool()) {
            for (int column = 1; column < ColumnCount; ++column)
                item->setForeground(column, muted);
        }
        if (key == selected)
            currentItem = item;
    }
    if (!currentItem && m_table->topLevelItemCount() > 0)
        currentItem = m_table->topLevelItem(0);
    if (currentItem)
        m_table->setCurrentItem(currentItem);
    m_syncing = false;
    updateActions();
}

void EfiBootDialog::updateActions()
{
    const bool running = isRunning();
    const bool supported = m_efi.value(QStringLiteral("supported")).toBool();
    const bool writable = supported && m_efi.value(QStringLiteral("writable")).toBool();
    const QString key = currentKey();
    const int index = indexOf(key);
    const QJsonObject entry = index >= 0 ? m_entries.at(index).toObject() : QJsonObject();
    const QJsonObject source = original(str(entry, "num"));
    const bool other = !source.isEmpty() && str(source, "kind") != QLatin1String("file");
    const auto set = [this, running, writable](Action id, bool applicable, const QString &reason = {}) {
        QAction *item = action(id);
        const QString base = item->property("dnoBaseTip").toString();
        item->setEnabled(!running && writable && applicable && reason.isEmpty());
        item->setToolTip(applicable && !reason.isEmpty() ? base + QLatin1Char('\n') + reason : base);
    };
    const bool hasEsp = !m_efi.value(QStringLiteral("esps")).toArray().isEmpty();
    set(CreateAction, true, hasEsp ? QString() : QStringLiteral("На хосте не найден раздел EFI"));
    set(EditAction, index >= 0, other ? str(source, "edit_reason") : QString());
    set(DeleteAction, index >= 0);
    set(UpAction, index > 0);
    set(DownAction, index >= 0 && index + 1 < m_entries.size());
    set(NextAction, index >= 0);
    set(OrderAction, index >= 0);
    set(RebuildAction, true, hasEsp ? QString() : QStringLiteral("На хосте не найден раздел EFI"));
    const bool dirty = isDirty();
    set(ResetAction, true, dirty ? QString() : QStringLiteral("Изменений нет"));
    set(ApplyAction, true, dirty ? QString() : QStringLiteral("Изменений нет"));
    action(NextAction)->setChecked(index >= 0 && key == m_next);
    action(OrderAction)->setChecked(index >= 0 && entry.value(QStringLiteral("in_order")).toBool());
    action(RefreshAction)->setEnabled(!running && !m_iid.isEmpty());
    m_optionsButton->setEnabled(action(NextAction)->isEnabled() || action(OrderAction)->isEnabled());
    m_timeout->setEnabled(!running && writable && m_efi.value(QStringLiteral("timeout")).isDouble());
    m_table->setEnabled(!running);
}

QString EfiBootDialog::currentKey() const
{
    QTreeWidgetItem *item = m_table->currentItem();
    return item ? item->data(NameColumn, KeyRole).toString() : QString();
}

void EfiBootDialog::selectKey(const QString &key)
{
    for (int index = 0; index < m_table->topLevelItemCount(); ++index) {
        QTreeWidgetItem *item = m_table->topLevelItem(index);
        if (item->data(NameColumn, KeyRole).toString() == key) {
            m_table->setCurrentItem(item);
            m_table->scrollToItem(item);
            break;
        }
    }
    updateActions();
}

// --- Изменения -------------------------------------------------------------------------------

void EfiBootDialog::addEntry(QJsonObject entry)
{
    if (str(entry, "key").isEmpty())
        entry.insert(QStringLiteral("key"), nextKey());
    entry.insert(QStringLiteral("num"), QString());
    if (!entry.contains(QStringLiteral("active")))
        entry.insert(QStringLiteral("active"), true);
    if (!entry.contains(QStringLiteral("in_order")))
        entry.insert(QStringLiteral("in_order"), true);
    for (const char *name : {"label", "device", "file", "args"}) {
        if (!entry.contains(QLatin1String(name)))
            entry.insert(QLatin1String(name), QString());
    }
    // Новая запись - после записей порядка загрузки: приоритеты остальных не меняются.
    int position = 0;
    while (position < m_entries.size() && m_entries.at(position).toObject().value(QStringLiteral("in_order")).toBool())
        ++position;
    m_entries.insert(position, entry);
    rebuildTable();
    selectKey(str(entry, "key"));
}

void EfiBootDialog::updateEntry(const QString &key, const QJsonObject &changes)
{
    const int index = indexOf(key);
    if (index < 0)
        return;
    QJsonObject entry = m_entries.at(index).toObject();
    for (auto it = changes.begin(); it != changes.end(); ++it) {
        if (it.key() != QLatin1String("key") && it.key() != QLatin1String("num"))
            entry.insert(it.key(), it.value());
    }
    m_entries.replace(index, entry);
    rebuildTable();
    selectKey(key);
}

void EfiBootDialog::deleteSelected()
{
    const int index = indexOf(currentKey());
    if (index < 0)
        return;
    if (str(m_entries.at(index).toObject(), "key") == m_next)
        m_next.clear();
    m_entries.removeAt(index);
    const int near = std::min<int>(index, int(m_entries.size()) - 1);
    const QString key = near >= 0 ? str(m_entries.at(near).toObject(), "key") : QString();
    rebuildTable();
    if (!key.isEmpty())
        selectKey(key);
}

void EfiBootDialog::moveSelected(int delta)
{
    const QString key = currentKey();
    const int index = indexOf(key);
    const int target = index + delta;
    if (index < 0 || target < 0 || target >= m_entries.size())
        return;
    const QJsonValue value = m_entries.at(index);
    m_entries.removeAt(index);
    m_entries.insert(target, value);
    rebuildTable();
    selectKey(key);
}

void EfiBootDialog::toggleNext()
{
    const QString key = currentKey();
    if (indexOf(key) < 0)
        return;
    m_next = m_next == key ? QString() : key;
    rebuildTable();
}

void EfiBootDialog::toggleOrder()
{
    const QString key = currentKey();
    const int index = indexOf(key);
    if (index < 0)
        return;
    QJsonObject entry = m_entries.at(index).toObject();
    const bool inOrder = !entry.value(QStringLiteral("in_order")).toBool();
    entry.insert(QStringLiteral("in_order"), inOrder);
    m_entries.removeAt(index);
    // Записи порядка загрузки идут первыми: запись встаёт в конец своей части списка.
    int position = 0;
    while (position < m_entries.size() && m_entries.at(position).toObject().value(QStringLiteral("in_order")).toBool())
        ++position;
    m_entries.insert(inOrder ? position : m_entries.size(), entry);
    rebuildTable();
    selectKey(key);
}

void EfiBootDialog::resetChanges()
{
    if (!m_efi.isEmpty() && !isRunning())
        applyEfi(m_efi, m_fingerprint);
}

void EfiBootDialog::createEntry()
{
    QString device;
    for (const QJsonValue &value : m_efi.value(QStringLiteral("esps")).toArray()) {
        if (value.toObject().value(QStringLiteral("esp")).toBool()) {
            device = str(value.toObject(), "device");
            break;
        }
    }
    EfiEntryDialog dialog(QStringLiteral("Новая запись загрузки"), m_efi, {{QStringLiteral("device"), device}}, false, this);
    if (dialog.exec() != QDialog::Accepted)
        return;
    addEntry({{QStringLiteral("label"), dialog.label()}, {QStringLiteral("device"), dialog.device()},
              {QStringLiteral("file"), dialog.file()}, {QStringLiteral("args"), dialog.args()}});
}

void EfiBootDialog::editEntry()
{
    const QString key = currentKey();
    const int index = indexOf(key);
    if (index < 0)
        return;
    const QJsonObject entry = m_entries.at(index).toObject();
    const bool binary = original(str(entry, "num")).value(QStringLiteral("args_binary")).toBool();
    EfiEntryDialog dialog(QStringLiteral("Запись %1").arg(str(entry, "label")), m_efi, entry, binary, this);
    if (dialog.exec() != QDialog::Accepted)
        return;
    QJsonObject changes{{QStringLiteral("label"), dialog.label()}, {QStringLiteral("device"), dialog.device()},
                        {QStringLiteral("file"), dialog.file()}};
    if (!binary)
        changes.insert(QStringLiteral("args"), dialog.args());
    updateEntry(key, changes);
}

void EfiBootDialog::rebuildEntries()
{
    if (isRunning() || m_efi.isEmpty())
        return;
    m_status->setText(QStringLiteral("Поиск загрузчиков…"));
    m_connection->request("POST", QStringLiteral("/partitions/efi/rebuild"),
                          QJsonObject{{QStringLiteral("iid"), m_iid}, {QStringLiteral("desired"), desired()}}, {}, this,
                          [this](const ApiResult &result) {
                              if (!result.ok) {
                                  m_status->setText(QStringLiteral("Не удалось: %1").arg(result.message));
                                  if (result.code == QLatin1String("stale"))
                                      startInspect();
                                  return;
                              }
                              const QJsonObject data = result.object();
                              const QStringList notes = data.value(QStringLiteral("notes")).toVariant().toStringList();
                              if (data.value(QStringLiteral("changed")).toBool()) {
                                  setEntries(data.value(QStringLiteral("entries")).toArray());
                                  m_status->setText(QStringLiteral("Записи дополнены: проверьте и примените"));
                              } else {
                                  m_status->setText(notes.value(0));
                              }
                              QMessageBox::information(this, windowTitle(), notes.join(QLatin1Char('\n')));
                          });
}

// --- Применение ------------------------------------------------------------------------------

void EfiBootDialog::applyChanges()
{
    if (!isDirty() || isRunning())
        return;
    m_status->setText(QStringLiteral("Проверка изменений…"));
    m_connection->request("POST", QStringLiteral("/partitions/efi/plan"),
                          QJsonObject{{QStringLiteral("iid"), m_iid}, {QStringLiteral("desired"), desired()}}, {}, this,
                          [this](const ApiResult &result) {
                              if (!result.ok) {
                                  m_status->setText(QStringLiteral("Изменения не проверены: %1").arg(result.message));
                                  if (result.code == QLatin1String("stale"))
                                      startInspect();
                                  return;
                              }
                              const QJsonObject plan = result.object();
                              const QJsonArray errors = plan.value(QStringLiteral("errors")).toArray();
                              if (!errors.isEmpty()) {
                                  QStringList lines;
                                  for (const QJsonValue &value : errors) {
                                      const QJsonObject error = value.toObject();
                                      const int index = indexOf(str(error, "key"));
                                      lines.append(index >= 0 ? QStringLiteral("«%1»: %2").arg(str(m_entries.at(index).toObject(), "label"),
                                                                                             str(error, "text"))
                                                              : str(error, "text"));
                                  }
                                  m_status->setText(QStringLiteral("В изменениях ошибка"));
                                  QMessageBox::warning(this, windowTitle(), lines.join(QLatin1Char('\n')));
                                  return;
                              }
                              QStringList lines;
                              const QStringList steps = plan.value(QStringLiteral("lines")).toVariant().toStringList();
                              for (int index = 0; index < steps.size(); ++index)
                                  lines.append(QStringLiteral("%1. %2").arg(index + 1).arg(steps.at(index)));
                              if (lines.isEmpty()) {
                                  m_status->setText(QStringLiteral("Изменений нет"));
                                  return;
                              }
                              QString text = QStringLiteral("Изменить записи загрузки на хосте %1:\n\n%2").arg(m_hostName, lines.join(QLatin1Char('\n')));
                              const QStringList warnings = plan.value(QStringLiteral("warnings")).toVariant().toStringList();
                              if (!warnings.isEmpty())
                                  text += QStringLiteral("\n\nВнимание:\n") + warnings.join(QLatin1Char('\n'));
                              text += QStringLiteral("\n\nНеверные записи загрузки могут помешать компьютеру загрузиться. Продолжить?");
                              QMessageBox box(QMessageBox::Warning, windowTitle(), text, QMessageBox::Yes | QMessageBox::No, this);
                              box.setDefaultButton(QMessageBox::No);
                              box.button(QMessageBox::Yes)->setText(QStringLiteral("Применить"));
                              if (box.exec() != QMessageBox::Yes) {
                                  m_status->clear();
                                  return;
                              }
                              startApply();
                          });
}

bool EfiBootDialog::startInspect()
{
    if (isRunning() || m_iid.isEmpty())
        return false;
    const QString runId = QUuid::createUuid().toString(QUuid::Id128);
    setRunning(runId, QStringLiteral("efi_inspect"));
    m_status->setText(QStringLiteral("Чтение записей загрузки…"));
    m_connection->request("POST", QStringLiteral("/partitions/runs"),
                          QJsonObject{{QStringLiteral("run_id"), runId}, {QStringLiteral("action"), QStringLiteral("efi_inspect")},
                                      {QStringLiteral("iid"), m_iid}},
                          {}, this, [this, runId](const ApiResult &result) {
                              if (result.ok || runId != m_runId)
                                  return;
                              setRunning({}, {});
                              m_status->setText(QStringLiteral("Чтение не запущено: %1").arg(result.message));
                          });
    return true;
}

bool EfiBootDialog::startApply()
{
    if (isRunning() || m_iid.isEmpty() || !isDirty())
        return false;
    const QString runId = QUuid::createUuid().toString(QUuid::Id128);
    setRunning(runId, QStringLiteral("efi_apply"));
    m_status->setText(QStringLiteral("Изменение записей загрузки…"));
    m_connection->request("POST", QStringLiteral("/partitions/runs"),
                          QJsonObject{{QStringLiteral("run_id"), runId}, {QStringLiteral("action"), QStringLiteral("efi_apply")},
                                      {QStringLiteral("iid"), m_iid}, {QStringLiteral("desired"), desired()},
                                      {QStringLiteral("fingerprint"), m_fingerprint}, {QStringLiteral("confirm"), true}},
                          {}, this, [this, runId](const ApiResult &result) {
                              if (result.ok || runId != m_runId)
                                  return;
                              setRunning({}, {});
                              m_status->setText(QStringLiteral("Не запущено: %1").arg(result.message));
                              if (result.code == QLatin1String("stale"))
                                  startInspect();
                          });
    return true;
}

void EfiBootDialog::setRunning(const QString &runId, const QString &action)
{
    const bool was = isRunning();
    m_runId = runId;
    m_runAction = action;
    m_progress->setVisible(!runId.isEmpty());
    if (m_efi.isEmpty())
        rebuildTable();
    else
        updateActions();
    if (m_hosts)
        m_hosts->setEnabled(!isRunning());
    if (was != isRunning())
        emit runningChanged(isRunning());
}

void EfiBootDialog::handleEvent(const QString &type, const QJsonObject &data)
{
    if (m_runId.isEmpty() || str(data, "client_id") != m_connection->clientId() || str(data, "run_id") != m_runId)
        return;
    if (type == QLatin1String("partitions.state")) {
        const QString phase = str(data, "phase");
        if (!phase.isEmpty() && str(data, "state") != QLatin1String("failed"))
            m_status->setText(phase + QStringLiteral("…"));
    } else if (type == QLatin1String("partitions.step")) {
        const int index = data.value(QStringLiteral("index")).toInt();
        if (str(data, "state") == QLatin1String("running"))
            m_status->setText(QStringLiteral("%1. %2").arg(index + 1).arg(str(data, "text")));
    } else if (type == QLatin1String("partitions.efi")) {
        const QJsonObject efi = data.value(QStringLiteral("efi")).toObject();
        if (m_runAction == QLatin1String("efi_apply")) {
            m_pendingEfi = efi;
            m_pendingFingerprint = str(data, "fingerprint");
        } else {
            applyEfi(efi, str(data, "fingerprint"));
        }
    } else if (type == QLatin1String("partitions.finished")) {
        onFinished(data);
    }
}

void EfiBootDialog::onFinished(const QJsonObject &data)
{
    const QString action = m_runAction;
    const bool ok = data.value(QStringLiteral("ok")).toBool();
    const QString error = str(data, "error");
    const QJsonObject fresh = m_pendingEfi;
    const QString fingerprint = m_pendingFingerprint;
    m_pendingEfi = {};
    m_pendingFingerprint.clear();
    setRunning({}, {});
    if (action == QLatin1String("efi_inspect")) {
        m_status->setText(ok ? QStringLiteral("Записей загрузки: %1").arg(m_entries.size())
                             : QStringLiteral("Чтение не удалось: %1").arg(error));
        rebuildTable();
        return;
    }
    const QStringList notes = data.value(QStringLiteral("notes")).toVariant().toStringList();
    if (ok) {
        if (!fresh.isEmpty())
            applyEfi(fresh, fingerprint);
        m_status->setText(QStringLiteral("Изменения записаны") + (notes.isEmpty() ? QString() : QStringLiteral(". ") + notes.join(QStringLiteral(". "))));
        return;
    }
    if (data.value(QStringLiteral("stale")).toBool()) {
        // Записи изменились до начала: ничего не выполнено, изменения окна остаются для проверки.
        if (!fresh.isEmpty()) {
            m_efi = fresh;
            m_fingerprint = fingerprint;
            rebuildTable();
        }
        m_status->setText(error);
        QMessageBox::warning(this, windowTitle(), error);
        return;
    }
    if (!fresh.isEmpty())
        applyEfi(fresh, fingerprint);
    const int done = data.value(QStringLiteral("done")).toArray().size();
    m_status->setText(QStringLiteral("Ошибка: %1").arg(error));
    QMessageBox::warning(this, windowTitle(),
                         QStringLiteral("Выполнено шагов: %1. Ошибка: %2\n\nСписок показывает записи хоста после сбоя.").arg(done).arg(error));
}

// --- Закрытие --------------------------------------------------------------------------------

bool EfiBootDialog::confirmClose()
{
    if (qApp->property("dnoQuitting").toBool())
        return true;
    if (isRunning() && m_runAction == QLatin1String("efi_apply"))
        return QMessageBox::question(this, windowTitle(),
                                     QStringLiteral("Записи загрузки изменяются на хосте и дойдут до конца без окна. Закрыть окно?"),
                                     QMessageBox::Yes | QMessageBox::No, QMessageBox::No) == QMessageBox::Yes;
    if (isDirty())
        return QMessageBox::question(this, windowTitle(), QStringLiteral("Изменения записей не применены. Закрыть окно без них?"),
                                     QMessageBox::Yes | QMessageBox::No, QMessageBox::No) == QMessageBox::Yes;
    return true;
}

void EfiBootDialog::reject()
{
    if (!confirmClose())
        return;
    if (isRunning() && m_runAction == QLatin1String("efi_inspect"))
        m_connection->request("POST", QStringLiteral("/partitions/runs/%1/cancel").arg(m_runId), QJsonObject(), {},
                              m_connection, [](const ApiResult &) {});
    QDialog::reject();
}

void EfiBootDialog::closeEvent(QCloseEvent *event)
{
    if (!confirmClose()) {
        event->ignore();
        return;
    }
    event->accept();
}

} // namespace dno
