#include "ui/commands/commandeditdialogs.h"

#include "ui/common/icons.h"
#include "ui/commands/scriptdialogs.h"
#include "ui/commands/scripteditor.h"

#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QKeySequence>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QPushButton>
#include <QShortcut>
#include <QTextEdit>
#include <QVBoxLayout>

namespace dno {

namespace {

const QString Splitter = QStringLiteral("::");

QString fileParamName(const QString &description)
{
    const QString name = description.mid(5).trimmed();
    return name.isEmpty() ? QStringLiteral("Файл") : name;
}

} // namespace

QString pythonJsonDumps(const QJsonValue &value)
{
    switch (value.type()) {
    case QJsonValue::Null:
    case QJsonValue::Undefined:
        return QStringLiteral("null");
    case QJsonValue::Bool:
        return value.toBool() ? QStringLiteral("true") : QStringLiteral("false");
    case QJsonValue::Double: {
        const QVariant variant = value.toVariant();
        if (variant.typeId() == QMetaType::LongLong)
            return QString::number(variant.toLongLong());
        const double number = value.toDouble();
        QString text = QString::number(number, 'g', 17);
        // repr() Python: наименьшая точность без потерь, у целого вещественного есть «.0».
        for (int precision = 1; precision <= 17; ++precision) {
            const QString candidate = QString::number(number, 'g', precision);
            if (candidate.toDouble() == number) {
                text = candidate;
                break;
            }
        }
        if (!text.contains(QLatin1Char('.')) && !text.contains(QLatin1Char('e')) && !text.contains(QLatin1Char('n')))
            text += QStringLiteral(".0");
        return text;
    }
    case QJsonValue::String: {
        // ensure_ascii=False: экранируются только кавычка, обратная косая и управляющие.
        const QString source = value.toString();
        QString out;
        out.reserve(source.size() + 2);
        out += QLatin1Char('"');
        for (const QChar ch : source) {
            switch (ch.unicode()) {
            case '"': out += QStringLiteral("\\\""); break;
            case '\\': out += QStringLiteral("\\\\"); break;
            case '\n': out += QStringLiteral("\\n"); break;
            case '\r': out += QStringLiteral("\\r"); break;
            case '\t': out += QStringLiteral("\\t"); break;
            case '\b': out += QStringLiteral("\\b"); break;
            case '\f': out += QStringLiteral("\\f"); break;
            default:
                if (ch.unicode() < 0x20)
                    out += QStringLiteral("\\u%1").arg(int(ch.unicode()), 4, 16, QLatin1Char('0'));
                else
                    out += ch;
            }
        }
        out += QLatin1Char('"');
        return out;
    }
    case QJsonValue::Array: {
        QStringList items;
        for (const QJsonValue &item : value.toArray())
            items.append(pythonJsonDumps(item));
        return QLatin1Char('[') + items.join(QStringLiteral(", ")) + QLatin1Char(']');
    }
    case QJsonValue::Object: {
        // Ключи по алфавиту: в таком порядке их пишет commands.json (sort_keys=True).
        const QJsonObject object = value.toObject();
        QStringList items;
        for (auto it = object.begin(); it != object.end(); ++it)
            items.append(pythonJsonDumps(QJsonValue(it.key())) + QStringLiteral(": ") + pythonJsonDumps(it.value()));
        return QLatin1Char('{') + items.join(QStringLiteral(", ")) + QLatin1Char('}');
    }
    }
    return QStringLiteral("null");
}

// --- BashEditorDialog ----------------------------------------------------------------------

BashEditorDialog::BashEditorDialog(QWidget *parent, const QString &initialText, const QStringList &customParams,
                                   std::optional<bool> background, std::optional<bool> desktopSession)
    : QDialog(parent), m_customParams(customParams)
{
    setSizeGripEnabled(true);
    setWindowTitle(QStringLiteral("Редактор Bash скрипта"));
    setMinimumSize(700, 440);
    resize(960, 640);
    auto *layout = new QVBoxLayout(this);
    m_scriptEditor = new ScriptEditor(this);
    m_menuBar = new QMenuBar(this);
    m_menuBar->setNativeMenuBar(false);
    layout->setMenuBar(m_menuBar);
    m_scriptEditor->attachMenuBar(m_menuBar);
    editor()->setPlaceholderText(QStringLiteral("Введите ваш bash скрипт здесь..."));
    layout->addWidget(m_scriptEditor);

    m_desktop = new QCheckBox(QStringLiteral("В окружении пользователя рабочего стола"), this);
    m_desktop->setIcon(icons::icon(QStringLiteral("command_desktop_session")));
    m_desktop->setProperty("dnoIconKey", QStringLiteral("command_desktop_session"));
    m_desktop->setIconSize(QSize(20, 20));
    m_desktop->setChecked(desktopSession.value_or(false));
    m_desktop->setVisible(desktopSession.has_value());
    m_desktop->setToolTip(QStringLiteral(
        "Этот SSH-шаг выполняется от пользователя активного рабочего стола. SSH-подключение использует ту же "
        "настроенную учётную запись. При смене режима общий shell открывается заново."));
    layout->addWidget(m_desktop);
    m_background = new QCheckBox(QStringLiteral("Запустить и не ждать"), this);
    m_background->setIcon(icons::icon(QStringLiteral("command_background")));
    m_background->setProperty("dnoIconKey", QStringLiteral("command_background"));
    m_background->setIconSize(QSize(20, 20));
    m_background->setChecked(background.value_or(false));
    m_background->setVisible(background.has_value());
    m_background->setToolTip(QStringLiteral(
        "Linux: отдельный процесс переживает закрытие SSH. После подтверждения выводятся PID и журнал "
        "stdout/stderr. Ошибки приложения после запуска сохраняются в журнале. Отмена задания после "
        "подтверждения не останавливает процесс."));
    layout->addWidget(m_background);
    if (!initialText.isEmpty())
        editor()->setPlainText(initialText);

    auto *buttonsLayout = new QHBoxLayout;
    buttonsLayout->setContentsMargins(0, 8, 0, 0);
    buttonsLayout->setSpacing(8);
    // Меню «Параметры».
    QMenu *menu = m_menuBar->addMenu(QStringLiteral("Параметры"));
    QMenu *standard = new QMenu(QStringLiteral("Стандартные параметры"), this);
    standard->setIcon(icons::icon(QStringLiteral("menu_file")));
    menu->addMenu(standard);
    for (const auto &[param, description] : standardParams()) {
        QAction *action = standard->addAction(QStringLiteral("%1 (%2)").arg(param, description));
        const QString value = param;
        connect(action, &QAction::triggered, this, [this, value] { insertParam(value); });
    }
    if (!m_customParams.isEmpty()) {
        QMenu *custom = new QMenu(QStringLiteral("Параметры команды"), this);
        custom->setIcon(icons::icon(QStringLiteral("command")));
        menu->addMenu(custom);
        for (int i = 0; i < m_customParams.size(); ++i) {
            const QString name = QStringLiteral("%param%1%").arg(i + 1);
            QAction *action = custom->addAction(QStringLiteral("%1 - %2").arg(name, m_customParams.at(i)));
            connect(action, &QAction::triggered, this, [this, name] { insertParam(name); });
        }
    }
    menu->addSeparator();
    menu->addAction(QStringLiteral("Справка по параметрам…"), this,
                    [this] { ParamsHelpDialog(this, m_customParams).exec(); });
    buttonsLayout->addStretch();
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    buttons->button(QDialogButtonBox::Ok)->setText(QStringLiteral("Сохранить"));
    buttons->button(QDialogButtonBox::Cancel)->setText(QStringLiteral("Отмена"));
    auto *save = new QShortcut(QKeySequence(QStringLiteral("Ctrl+Return")), this);
    connect(save, &QShortcut::activated, this, &QDialog::accept);
    buttonsLayout->addWidget(buttons);
    layout->addLayout(buttonsLayout);
}

ShellCodeEditor *BashEditorDialog::editor() const
{
    return m_scriptEditor->editor();
}

QString BashEditorDialog::text() const
{
    return editor()->toPlainText();
}

bool BashEditorDialog::background() const
{
    return m_background->isChecked();
}

bool BashEditorDialog::desktopSession() const
{
    return m_desktop->isChecked();
}

void BashEditorDialog::insertParam(const QString &param)
{
    editor()->textCursor().insertText(param);
    editor()->setFocus();
}

// --- SftpCommandEditorDialog ---------------------------------------------------------------

SftpCommandEditorDialog::SftpCommandEditorDialog(QWidget *parent, const QString &initialText, const QStringList &customParams)
    : QDialog(parent), m_customParams(customParams)
{
    setSizeGripEnabled(true);
    setWindowTitle(QStringLiteral("Редактор команд SFTP"));
    setMinimumSize(600, 240);
    resize(600, 240);

    auto *layout = new QVBoxLayout(this);
    layout->addWidget(new QLabel(QStringLiteral("Направление:")));
    m_direction = new QComboBox(this);
    m_direction->addItems({QStringLiteral("С локального на удаленный"), QStringLiteral("С удаленного на локальный")});
    layout->addWidget(m_direction);
    QFont font(QStringLiteral("Monospace"));
    font.setStyleHint(QFont::TypeWriter);
    layout->addWidget(new QLabel(QStringLiteral("Путь файла, который нужно скопировать:")));
    auto *fromRow = new QHBoxLayout;
    m_from = new QTextEdit(this);
    m_from->setPlaceholderText(QStringLiteral("Путь файла, который нужно скопировать"));
    m_from->setFont(font);
    fromRow->addWidget(m_from);
    m_browseFrom = new QPushButton(this);
    m_browseFrom->setIcon(icons::icon(QStringLiteral("folder")));
    m_browseFrom->setToolTip(QStringLiteral("Выбрать локальный файл"));
    m_browseFrom->setFixedSize(32, 32);
    connect(m_browseFrom, &QPushButton::clicked, this, [this] { browseFile(m_from); });
    fromRow->addWidget(m_browseFrom);
    fromRow->addWidget(parameterButton(m_from));
    layout->addLayout(fromRow);
    layout->addWidget(new QLabel(QStringLiteral("Путь файла, куда нужно скопировать:")));
    auto *toRow = new QHBoxLayout;
    m_to = new QTextEdit(this);
    m_to->setPlaceholderText(QStringLiteral("Путь файла, куда нужно скопировать"));
    m_to->setFont(font);
    toRow->addWidget(m_to);
    m_browseTo = new QPushButton(this);
    m_browseTo->setIcon(icons::icon(QStringLiteral("folder")));
    m_browseTo->setToolTip(QStringLiteral("Выбрать локальный файл"));
    m_browseTo->setFixedSize(32, 32);
    connect(m_browseTo, &QPushButton::clicked, this, [this] { browseFile(m_to); });
    toRow->addWidget(m_browseTo);
    toRow->addWidget(parameterButton(m_to));
    layout->addLayout(toRow);

    auto *upload = new QPushButton(QStringLiteral("Файл задачи → домашняя папка пользователя…"), this);
    auto *uploadMenu = new QMenu(upload);
    for (int i = 0; i < m_customParams.size(); ++i) {
        if (m_customParams.at(i).startsWith(QLatin1String("file:"))) {
            const int number = i + 1;
            QAction *action = uploadMenu->addAction(fileParamName(m_customParams.at(i)));
            connect(action, &QAction::triggered, this, [this, number] { setHomeUpload(number); });
        }
    }
    upload->setMenu(uploadMenu);
    upload->setEnabled(!uploadMenu->actions().isEmpty());
    upload->setToolTip(QStringLiteral("Выберите файловый параметр задачи: оба пути будут заполнены автоматически. "
                                      "Добавьте параметр задачи и выберите для него тип «Файл»."));
    layout->addWidget(upload);
    auto *hint = new QLabel(QStringLiteral(
        "~ в локальном пути - домашняя папка оператора. С хоста можно скачать каталог целиком: путь с «/» на "
        "конце копирует содержимое прямо в папку назначения, без «/» - вместе с самим каталогом. Ссылки пропускаются."));
    hint->setWordWrap(true);
    layout->addWidget(hint);
    m_buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    connect(m_buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(m_buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    layout->addWidget(m_buttons);
    m_direction->setCurrentIndex(0);
    updateBrowseButtons();
    connect(m_from, &QTextEdit::textChanged, this, &SftpCommandEditorDialog::commandChanged);
    connect(m_to, &QTextEdit::textChanged, this, &SftpCommandEditorDialog::commandChanged);
    connect(m_direction, &QComboBox::currentIndexChanged, this, &SftpCommandEditorDialog::commandChanged);
    connect(m_direction, &QComboBox::currentIndexChanged, this, &SftpCommandEditorDialog::updateBrowseButtons);

    // Разбор исходного шага: «источник::назначение», удалённая сторона - «логин@хост:путь».
    const QStringList parts = initialText.split(Splitter);
    if (parts.size() != 2) {
        okButton()->setEnabled(false);
        return;
    }
    const QStringList source = parts.at(0).split(QLatin1Char(':')).size() > 1
                                   ? QStringList{parts.at(0).section(QLatin1Char(':'), 0, 0), parts.at(0).section(QLatin1Char(':'), 1)}
                                   : QStringList{parts.at(0)};
    const QStringList dest = parts.at(1).split(QLatin1Char(':')).size() > 1
                                 ? QStringList{parts.at(1).section(QLatin1Char(':'), 0, 0), parts.at(1).section(QLatin1Char(':'), 1)}
                                 : QStringList{parts.at(1)};
    if (source.size() == 2 && source.at(0).contains(QLatin1Char('@'))) {
        m_from->setText(source.last());
        m_direction->setCurrentIndex(1);
    } else {
        m_from->setText(source.join(QLatin1Char(':')));
    }
    if (dest.size() == 2 && dest.at(0).contains(QLatin1Char('@'))) {
        m_to->setText(dest.last());
        m_direction->setCurrentIndex(0);
    } else {
        m_to->setText(dest.join(QLatin1Char(':')));
    }
    commandChanged();
    updateBrowseButtons();
}

QPushButton *SftpCommandEditorDialog::okButton() const
{
    return m_buttons->button(QDialogButtonBox::Ok);
}

void SftpCommandEditorDialog::setHomeUpload(int number)
{
    m_direction->setCurrentIndex(0);
    m_from->setPlainText(QStringLiteral("%param%1%").arg(number));
    m_to->setPlainText(QStringLiteral("%active_home%/%param%1:filename%").arg(number));
}

QPushButton *SftpCommandEditorDialog::parameterButton(QTextEdit *editor)
{
    auto *button = new QPushButton(QStringLiteral("Параметры"), this);
    auto *menu = new QMenu(button);
    QList<std::pair<QString, QString>> entries{
        {QStringLiteral("Домашняя папка активного пользователя"), QStringLiteral("%active_home%")},
        {QStringLiteral("Имя активного пользователя"), QStringLiteral("%active_user%")},
        {QStringLiteral("Имя хоста"), QStringLiteral("%hostname%")},
    };
    for (int i = 0; i < m_customParams.size(); ++i) {
        const QString description = m_customParams.at(i);
        entries.append({description, QStringLiteral("%param%1%").arg(i + 1)});
        if (description.startsWith(QLatin1String("file:")))
            entries.append({QStringLiteral("Имя файла: %1").arg(description.mid(5)), QStringLiteral("%param%1:filename%").arg(i + 1)});
    }
    for (const auto &[label, token] : entries) {
        QAction *action = menu->addAction(label);
        const QString value = token;
        connect(action, &QAction::triggered, this, [editor, value] { editor->insertPlainText(value); });
    }
    button->setMenu(menu);
    return button;
}

void SftpCommandEditorDialog::browseFile(QTextEdit *editor)
{
    const QString path = QFileDialog::getOpenFileName(this, QStringLiteral("Выберите файл"), QDir::homePath(),
                                                      QStringLiteral("Все файлы (*)"));
    if (path.isEmpty())
        return;
    // Файл внутри каталога программы - относительный путь, иначе абсолютный.
    const QString relative = QDir(QCoreApplication::applicationDirPath()).relativeFilePath(path);
    if (!relative.startsWith(QLatin1String("..")) && !QDir::isAbsolutePath(relative))
        editor->setPlainText(QDir::toNativeSeparators(relative));
    else
        editor->setPlainText(path);
}

void SftpCommandEditorDialog::updateBrowseButtons()
{
    const int index = m_direction->currentIndex();
    m_browseFrom->setEnabled(index == 0);
    m_browseTo->setEnabled(index == 1);
}

QString SftpCommandEditorDialog::text() const
{
    if (m_direction->currentIndex() == 0)
        return m_from->toPlainText() + Splitter + QStringLiteral("%login%@%hostname%:") + m_to->toPlainText();
    return QStringLiteral("%login%@%hostname%:") + m_from->toPlainText() + Splitter + m_to->toPlainText();
}

void SftpCommandEditorDialog::commandChanged()
{
    const QString command = QStringLiteral("sftp ") + text();
    m_from->setToolTip(command);
    m_to->setToolTip(command);
    okButton()->setEnabled(!m_from->toPlainText().isEmpty() && !m_to->toPlainText().isEmpty());
}

// --- ParameterEditDialog -------------------------------------------------------------------

ParameterEditDialog::ParameterEditDialog(const QString &value, QWidget *parent) : QDialog(parent)
{
    setWindowTitle(QStringLiteral("Параметр задачи"));
    setMinimumWidth(380);
    auto *layout = new QVBoxLayout(this);
    auto *form = new QFormLayout;
    const bool isFile = value.startsWith(QLatin1String("file:"));
    m_name = new QLineEdit(isFile ? value.mid(5) : value);
    m_name->setPlaceholderText(QStringLiteral("Например: Файл для отправки"));
    m_type = new QComboBox;
    m_type->addItems({QStringLiteral("Текст"), QStringLiteral("Файл")});
    m_type->setCurrentIndex(isFile ? 1 : 0);
    form->addRow(QStringLiteral("Название:"), m_name);
    form->addRow(QStringLiteral("Тип:"), m_type);
    layout->addLayout(form);
    auto *hint = new QLabel(QStringLiteral("При запуске задачи тип «Файл» показывает поле пути и кнопку «Обзор…»."));
    hint->setWordWrap(true);
    layout->addWidget(hint);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    connect(m_name, &QLineEdit::textChanged, this, [buttons](const QString &text) {
        buttons->button(QDialogButtonBox::Ok)->setEnabled(!text.trimmed().isEmpty());
    });
    buttons->button(QDialogButtonBox::Ok)->setEnabled(!m_name->text().trimmed().isEmpty());
    layout->addWidget(buttons);
}

QString ParameterEditDialog::value() const
{
    const QString name = m_name->text().trimmed();
    return m_type->currentIndex() == 1 ? QStringLiteral("file:") + name : name;
}

// --- ParamsInputDialog ---------------------------------------------------------------------

ParamsInputDialog::ParamsInputDialog(const QStringList &params, QWidget *parent) : QDialog(parent)
{
    setSizeGripEnabled(true);
    setWindowTitle(QStringLiteral("Редактирование параметров"));
    setMinimumSize(400, 300);
    auto *layout = new QVBoxLayout;
    layout->addWidget(new QLabel(QStringLiteral("Параметры команды:")));
    m_list = new QListWidget;
    // Исходные строки без выбора; выбирается только добавленная кнопкой.
    for (const QString &value : params) {
        auto *item = new QListWidgetItem;
        setItemValue(item, value);
        m_list->addItem(item);
    }
    connect(m_list, &QListWidget::itemDoubleClicked, this, [this] { editParam(); });
    layout->addWidget(m_list);
    auto *buttonsLayout = new QHBoxLayout;
    auto *add = new QPushButton(QStringLiteral("Добавить"));
    connect(add, &QPushButton::clicked, this, &ParamsInputDialog::addParam);
    buttonsLayout->addWidget(add);
    auto *edit = new QPushButton(QStringLiteral("Изменить"));
    connect(edit, &QPushButton::clicked, this, &ParamsInputDialog::editParam);
    buttonsLayout->addWidget(edit);
    auto *remove = new QPushButton(QStringLiteral("Удалить"));
    connect(remove, &QPushButton::clicked, this, &ParamsInputDialog::removeParam);
    buttonsLayout->addWidget(remove);
    layout->addLayout(buttonsLayout);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    layout->addWidget(buttons);
    setLayout(layout);
}

void ParamsInputDialog::setItemValue(QListWidgetItem *item, const QString &value)
{
    // Понятное название и тип; формат хранения - в данных строки.
    const bool isFile = value.startsWith(QLatin1String("file:"));
    item->setText(QStringLiteral("%1 - %2").arg(isFile ? value.mid(5) : value,
                                                isFile ? QStringLiteral("Файл") : QStringLiteral("Текст")));
    item->setData(Qt::UserRole, value);
}

void ParamsInputDialog::appendParam(const QString &value)
{
    auto *item = new QListWidgetItem;
    setItemValue(item, value);
    m_list->addItem(item);
    m_list->setCurrentItem(item);
}

void ParamsInputDialog::addParam()
{
    ParameterEditDialog dialog(QString(), this);
    if (dialog.exec() == QDialog::Accepted)
        appendParam(dialog.value());
}

void ParamsInputDialog::editParam()
{
    QListWidgetItem *current = m_list->currentItem();
    if (!current) {
        QMessageBox::warning(this, QStringLiteral("Ошибка"), QStringLiteral("Выберите параметр для редактирования"));
        return;
    }
    ParameterEditDialog dialog(current->data(Qt::UserRole).toString(), this);
    if (dialog.exec() == QDialog::Accepted)
        setItemValue(current, dialog.value());
}

void ParamsInputDialog::removeParam()
{
    QListWidgetItem *current = m_list->currentItem();
    if (!current) {
        QMessageBox::warning(this, QStringLiteral("Ошибка"), QStringLiteral("Выберите параметр для удаления"));
        return;
    }
    if (QMessageBox::question(this, QStringLiteral("Подтверждение"),
                              QStringLiteral("Вы уверены, что хотите удалить этот параметр?"),
                              QMessageBox::Yes | QMessageBox::No, QMessageBox::No) == QMessageBox::Yes)
        delete m_list->takeItem(m_list->row(current));
}

QStringList ParamsInputDialog::params() const
{
    QStringList out;
    for (int i = 0; i < m_list->count(); ++i)
        out.append(m_list->item(i)->data(Qt::UserRole).toString());
    return out;
}

// --- ExportCommandDialog -------------------------------------------------------------------

ExportCommandDialog::ExportCommandDialog(QWidget *parent, const QJsonValue &commands) : QDialog(parent)
{
    setSizeGripEnabled(true);
    // Текст в записи json.dumps (pythonJsonDumps).
    m_encoded = QString::fromLatin1(pythonJsonDumps(commands).toUtf8().toBase64());
    const bool full = commands.isObject();
    setWindowTitle(full ? QStringLiteral("Экспорт полной команды") : QStringLiteral("Экспорт команд"));
    setMinimumWidth(400);
    auto *layout = new QVBoxLayout(this);
    auto *info = new QLabel(full ? QStringLiteral("Скопируйте текст для экспорта команды (включая имя, описание, таймаут, параметры):")
                                 : QStringLiteral("Скопируйте текст для экспорта команд:"));
    info->setWordWrap(true);
    layout->addWidget(info);
    m_text = new QTextEdit;
    m_text->setReadOnly(true);
    m_text->setText(m_encoded);
    layout->addWidget(m_text, 1);
    auto *buttons = new QHBoxLayout;
    auto *copy = new QPushButton(QStringLiteral("Копировать"));
    connect(copy, &QPushButton::clicked, m_text, &QTextEdit::selectAll);
    connect(copy, &QPushButton::clicked, m_text, &QTextEdit::copy);
    buttons->addWidget(copy);
    buttons->addStretch();
    auto *ok = new QPushButton(QStringLiteral("OK"));
    connect(ok, &QPushButton::clicked, this, &QDialog::accept);
    buttons->addWidget(ok);
    layout->addLayout(buttons);
    // Текст сразу выделен и скопирован.
    m_text->selectAll();
    m_text->copy();
}

// --- ImportCommandDialog -------------------------------------------------------------------

ImportCommandDialog::ImportCommandDialog(QWidget *parent) : QDialog(parent)
{
    setWindowTitle(QStringLiteral("Импорт команды"));
    setMinimumWidth(400);
    setSizeGripEnabled(true);
    auto *layout = new QVBoxLayout(this);
    auto *info = new QLabel(QStringLiteral("Вставьте закодированный текст команды:\nПоддерживается импорт как отдельных команд, "
                                           "так и полных команд со всей информацией."));
    info->setWordWrap(true);
    info->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Maximum);
    layout->addWidget(info);
    m_text = new QTextEdit;
    m_text->setPlaceholderText(QStringLiteral("Вставьте данные команды..."));
    m_text->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Expanding);
    layout->addWidget(m_text, 1);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    layout->addWidget(buttons);
}

ImportCommandDialog::Decoded ImportCommandDialog::decodedCommand() const
{
    Decoded result;
    const QString encoded = m_text->toPlainText().trimmed();
    if (encoded.isEmpty()) {
        result.error = QStringLiteral("Текст команды пуст");
        return result;
    }
    const QByteArray json = QByteArray::fromBase64(encoded.toUtf8());
    QJsonParseError error;
    const QJsonDocument doc = QJsonDocument::fromJson(json, &error);
    if (error.error != QJsonParseError::NoError) {
        result.error = QStringLiteral("Ошибка декодирования JSON: %1").arg(error.errorString());
        return result;
    }
    auto checkSteps = [&result](const QJsonArray &steps) {
        for (const QJsonValue &step : steps) {
            if (!step.isObject()) {
                result.error = QStringLiteral("Каждая команда должна быть словарём");
                return false;
            }
            if (!step.toObject().contains(QStringLiteral("type")) || !step.toObject().contains(QStringLiteral("text"))) {
                result.error = QStringLiteral("Каждая команда должна иметь 'type' и 'text'");
                return false;
            }
        }
        return true;
    };
    if (doc.isObject()) {
        // Полная задача: имя не нужно, при импорте остаётся имя текущей задачи.
        const QJsonObject data = doc.object();
        if (!data.contains(QStringLiteral("commands"))) {
            result.error = QStringLiteral("Отсутствует поле 'commands'");
            return result;
        }
        if (!data.value(QStringLiteral("commands")).isArray()) {
            result.error = QStringLiteral("Поле 'commands' должно быть списком");
            return result;
        }
        if (!checkSteps(data.value(QStringLiteral("commands")).toArray()))
            return result;
        result.isFullCommand = true;
        result.data = data;
        return result;
    }
    if (doc.isArray()) {
        if (!checkSteps(doc.array()))
            return result;
        result.data = doc.array();
        return result;
    }
    result.error = QStringLiteral("Неверный формат данных");
    return result;
}

} // namespace dno
