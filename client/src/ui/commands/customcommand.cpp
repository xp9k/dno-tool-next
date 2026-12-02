#include "ui/commands/customcommand.h"

#include "ui/common/icons.h"
#include "ui/commands/scriptdialogs.h"
#include "ui/commands/scripteditor.h"
#include "ui/common/viewstate.h"

#include <QAction>
#include <QCheckBox>
#include <QComboBox>
#include <QFile>
#include <QFileDialog>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QItemSelectionModel>
#include <QJsonArray>
#include <QKeySequence>
#include <QLabel>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QPushButton>
#include <QRegularExpression>
#include <QShortcut>
#include <QSpinBox>
#include <QSplitter>
#include <QStringDecoder>
#include <QTableWidget>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>

#include <set>

namespace dno {

namespace {

const QString TaskName = QStringLiteral("Своя команда");
const QString EmptyScriptError = QStringLiteral("введите текст команды");
const QList<int> TimeoutPresets{30, 60, 300, 900, 1800, 3600, 7200, 14400};
// Скрипт крупнее не читается из файла: окно рассчитано на разовые команды.
constexpr qint64 MaxScriptFileBytes = 1024 * 1024;

// shlex.quote: безопасные символы как есть, иначе в одинарных кавычках.
QString shellQuote(const QString &value)
{
    if (value.isEmpty())
        return QStringLiteral("''");
    static const QRegularExpression unsafe(QStringLiteral("[^A-Za-z0-9_@%+=:,./-]"));
    if (!unsafe.match(value).hasMatch())
        return value;
    QString quoted = value;
    quoted.replace(QLatin1String("'"), QLatin1String("'\"'\"'"));
    return QLatin1Char('\'') + quoted + QLatin1Char('\'');
}

QString hostTitle(const CommandHost &host)
{
    const QString name = host.name.trimmed();
    const QString address = host.host.trimmed();
    if (!name.isEmpty() && !address.isEmpty() && name != address)
        return QStringLiteral("%1 (%2)").arg(name, address);
    if (!name.isEmpty())
        return name;
    return address.isEmpty() ? QStringLiteral("без имени") : address;
}

QString pluralHostsLocative(int count)
{
    return count % 10 == 1 && count % 100 != 11 ? QStringLiteral("хосте") : QStringLiteral("хостах");
}

} // namespace

// --- Модель ------------------------------------------------------------------------------

QString envNameError(const QString &name)
{
    if (name.isEmpty())
        return QStringLiteral("у переменной окружения нет имени");
    static const QRegularExpression valid(QStringLiteral("^[A-Za-z_][A-Za-z0-9_]*$"));
    if (!valid.match(name).hasMatch())
        return QStringLiteral("недопустимое имя переменной «%1»: только латинские буквы, цифры и «_», первой не может быть цифра")
            .arg(name);
    return {};
}

QString formatDuration(int seconds)
{
    seconds = qMax(0, seconds);
    const int days = seconds / 86400;
    int rest = seconds % 86400;
    const int hours = rest / 3600;
    rest %= 3600;
    const int minutes = rest / 60;
    const int secs = rest % 60;
    QStringList parts;
    for (const auto &[value, unit] : {std::pair{days, "д"}, std::pair{hours, "ч"}, std::pair{minutes, "мин"},
                                      std::pair{secs, "с"}}) {
        if (value)
            parts.append(QStringLiteral("%1 %2").arg(value).arg(QString::fromUtf8(unit)));
    }
    return parts.isEmpty() ? QStringLiteral("0 с") : parts.mid(0, 2).join(QLatin1Char(' '));
}

QStringList CustomCommand::errors() const
{
    QStringList problems;
    if (script.trimmed().isEmpty())
        problems.append(EmptyScriptError);
    if (timeout < MinTimeoutSec || timeout > MaxTimeoutSec)
        problems.append(QStringLiteral("таймаут должен быть от %1 с до %2").arg(MinTimeoutSec).arg(formatDuration(MaxTimeoutSec)));
    std::set<QString> seen;
    for (const auto &[name, value] : env) {
        Q_UNUSED(value);
        const QString error = envNameError(name);
        if (!error.isEmpty())
            problems.append(error);
        else if (seen.count(name))
            problems.append(QStringLiteral("переменная «%1» указана дважды").arg(name));
        seen.insert(name);
    }
    return problems;
}

QString CustomCommand::scriptText() const
{
    // Строка export первой заставляет авто-sudo обернуть весь текст.
    if (env.isEmpty())
        return script;
    QStringList exports;
    for (const auto &[name, value] : env)
        exports.append(QStringLiteral("export %1=%2").arg(name, shellQuote(value)));
    return exports.join(QLatin1Char('\n')) + QLatin1Char('\n') + script;
}

QJsonObject CustomCommand::buildTask() const
{
    return QJsonObject{
        {QStringLiteral("name"), TaskName},
        {QStringLiteral("description"), QStringLiteral("Разовая команда из окна «Своя команда»")},
        {QStringLiteral("commands"), QJsonArray{QJsonObject{{QStringLiteral("type"), QStringLiteral("ssh")},
                                                            {QStringLiteral("text"), scriptText()},
                                                            {QStringLiteral("desktop_session"), desktopSession},
                                                            {QStringLiteral("background"), background}}}},
        {QStringLiteral("params"), QJsonArray()},
        {QStringLiteral("timeout"), timeout},
    };
}

QByteArray CustomCommandStore::geometry() const
{
    return ViewState().get(QStringLiteral("custom_command"), QStringLiteral("geometry")).toByteArray();
}

void CustomCommandStore::saveGeometry(const QByteArray &value) const
{
    ViewState().set(QStringLiteral("custom_command"), QStringLiteral("geometry"), value);
}

// --- Окно --------------------------------------------------------------------------------

CustomCommandDialog::CustomCommandDialog(const QList<CommandHost> &hosts, CustomCommandStore *store, int defaultTimeout,
                                         QWidget *parent)
    : QDialog(parent), m_hosts(hosts), m_store(store),
      m_defaultTimeout(qMin(qMax(defaultTimeout ? defaultTimeout : 300, CustomCommand::MinTimeoutSec),
                            CustomCommand::MaxTimeoutSec))
{
    setWindowTitle(TaskName);
    setSizeGripEnabled(true);
    setMinimumSize(720, 440);

    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(10, 6, 10, 10);
    layout->setSpacing(8);
    m_menuBar = new QMenuBar(this);
    m_menuBar->setNativeMenuBar(false);
    layout->setMenuBar(m_menuBar);

    auto *top = new QHBoxLayout;
    top->setSpacing(6);
    auto *hostsIcon = new QLabel(this);
    hostsIcon->setPixmap(icons::icon(QStringLiteral("menu_hosts")).pixmap(20, 20));
    top->addWidget(hostsIcon);
    m_hostsLabel = new QLabel(this);
    m_hostsLabel->setTextFormat(Qt::PlainText);
    top->addWidget(m_hostsLabel, 1);
    layout->addLayout(top);

    m_splitter = new QSplitter(Qt::Horizontal, this);
    m_splitter->setChildrenCollapsible(false);
    m_scriptEditor = new ScriptEditor(this);
    editor()->setPlaceholderText(QStringLiteral("Команда или скрипт bash, например:\n\n"
                                                "uptime\n"
                                                "df -h /\n\n"
                                                "%hostname%, %name% и другие параметры подставляются для каждого хоста "
                                                "(меню «Параметры»)."));
    buildMenus();
    m_splitter->addWidget(m_scriptEditor);
    m_splitter->addWidget(buildOptions());
    m_splitter->setStretchFactor(0, 1);
    m_splitter->setStretchFactor(1, 0);
    m_splitter->setSizes({700, 330});
    layout->addWidget(m_splitter, 1);

    auto *bottom = new QHBoxLayout;
    bottom->setSpacing(8);
    m_messageLabel = new QLabel(this);
    m_messageLabel->setWordWrap(true);
    bottom->addWidget(m_messageLabel, 1);
    m_cancelButton = new QPushButton(QStringLiteral("Отмена"), this);
    m_cancelButton->setAutoDefault(false);
    bottom->addWidget(m_cancelButton);
    m_runButton = new QPushButton(QStringLiteral("Выполнить"), this);
    m_runButton->setIcon(icons::icon(QStringLiteral("result_executing")));
    m_runButton->setProperty("dnoIconKey", QStringLiteral("result_executing"));
    m_runButton->setIconSize(QSize(20, 20));
    m_runButton->setDefault(true);
    m_runButton->setToolTip(QStringLiteral("Выполнить на отмеченных хостах (Ctrl+Enter)"));
    bottom->addWidget(m_runButton);
    layout->addLayout(bottom);
    for (const char *sequence : {"Ctrl+Return", "Ctrl+Enter"}) {
        auto *shortcut = new QShortcut(QKeySequence(QString::fromLatin1(sequence)), this);
        connect(shortcut, &QShortcut::activated, this, &CustomCommandDialog::onRun);
    }

    connect(editor(), &QPlainTextEdit::textChanged, this, &CustomCommandDialog::updateState);
    connect(m_environment, &QComboBox::currentIndexChanged, this, [this] { updateState(); });
    connect(m_background, &QCheckBox::toggled, this, [this] { updateState(); });
    connect(m_timeout, &QSpinBox::valueChanged, this, [this] { updateState(); });
    connect(m_envTable, &QTableWidget::itemChanged, this, [this] { updateState(); });
    connect(m_envTable, &QTableWidget::itemSelectionChanged, this, &CustomCommandDialog::updateEnvButtons);
    connect(m_envAdd, &QPushButton::clicked, this, &CustomCommandDialog::addEnvRow);
    connect(m_envRemove, &QPushButton::clicked, this, &CustomCommandDialog::removeEnvRows);
    connect(m_cancelButton, &QPushButton::clicked, this, &QDialog::reject);
    connect(m_runButton, &QPushButton::clicked, this, &CustomCommandDialog::onRun);

    apply(m_store ? m_store->draft : std::nullopt);
    const QByteArray geometry = m_store ? m_store->geometry() : QByteArray();
    if (!geometry.isEmpty())
        restoreGeometry(geometry);
    else
        resize(1040, 620);
    QTimer::singleShot(0, editor(), [this] { editor()->setFocus(); });
}

ShellCodeEditor *CustomCommandDialog::editor() const
{
    return m_scriptEditor->editor();
}

void CustomCommandDialog::buildMenus()
{
    QMenu *fileMenu = m_menuBar->addMenu(QStringLiteral("📁 Файл"));
    auto *open = new QAction(QStringLiteral("Открыть скрипт…"), this);
    open->setIcon(icons::icon(QStringLiteral("menu_edit_file")));
    open->setProperty("dnoIconKey", QStringLiteral("menu_edit_file"));
    open->setShortcut(QKeySequence(QStringLiteral("Ctrl+O")));
    connect(open, &QAction::triggered, this, &CustomCommandDialog::openScript);
    fileMenu->addAction(open);
    addAction(open);

    m_scriptEditor->attachMenuBar(m_menuBar);

    QMenu *paramsMenu = m_menuBar->addMenu(QStringLiteral("% Параметры"));
    QMenu *standard = paramsMenu->addMenu(QStringLiteral("Подставить параметр хоста"));
    standard->setIcon(icons::icon(QStringLiteral("menu_file")));
    standard->menuAction()->setProperty("dnoIconKey", QStringLiteral("menu_file"));
    for (const auto &[param, description] : standardParams()) {
        QAction *action = standard->addAction(QStringLiteral("%1  -  %2").arg(param, description));
        const QString value = param;
        connect(action, &QAction::triggered, this, [this, value] { insertParam(value); });
    }
    paramsMenu->addSeparator();
    QAction *help = paramsMenu->addAction(QStringLiteral("Справка по параметрам…"));
    help->setIcon(icons::icon(QStringLiteral("menu_help")));
    help->setProperty("dnoIconKey", QStringLiteral("menu_help"));
    connect(help, &QAction::triggered, this, [this] { ParamsHelpDialog(this).exec(); });
}

QWidget *CustomCommandDialog::buildOptions()
{
    auto *panel = new QWidget(this);
    panel->setMinimumWidth(290);
    auto *column = new QVBoxLayout(panel);
    column->setContentsMargins(6, 0, 0, 0);
    column->setSpacing(8);

    auto *run = new QGroupBox(QStringLiteral("Запуск"), panel);
    auto *form = new QFormLayout(run);
    form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    m_environment = new QComboBox(run);
    m_environment->addItem(icons::icon(QStringLiteral("command_ssh")), QStringLiteral("Пользователь SSH"), false);
    m_environment->addItem(icons::icon(QStringLiteral("command_desktop_session")),
                           QStringLiteral("Рабочий стол пользователя"), true);
    m_environment->setToolTip(QStringLiteral(
        "«Пользователь SSH» - от учётной записи из учётных данных хоста; sudo и локаль по настройкам SSH.\n"
        "«Рабочий стол пользователя» - от пользователя активного графического сеанса, с его DISPLAY и DBus: "
        "для notify-send, запуска программ и настроек рабочего стола."));
    form->addRow(QStringLiteral("Окружение:"), m_environment);

    auto *timeoutRow = new QHBoxLayout;
    timeoutRow->setSpacing(4);
    m_timeout = new QSpinBox(run);
    m_timeout->setRange(CustomCommand::MinTimeoutSec, CustomCommand::MaxTimeoutSec);
    m_timeout->setSuffix(QStringLiteral(" сек"));
    m_timeout->setAccelerated(true);
    m_timeout->setToolTip(QStringLiteral("Сколько ждать завершения на каждом хосте. По истечении команда "
                                         "прерывается и считается ошибкой."));
    timeoutRow->addWidget(m_timeout, 1);
    m_timeoutPresets = new QToolButton(run);
    m_timeoutPresets->setText(QStringLiteral("▾"));
    m_timeoutPresets->setToolTip(QStringLiteral("Выбрать готовое значение"));
    m_timeoutPresets->setPopupMode(QToolButton::InstantPopup);
    auto *presets = new QMenu(m_timeoutPresets);
    for (int seconds : TimeoutPresets) {
        QAction *action = presets->addAction(formatDuration(seconds));
        connect(action, &QAction::triggered, this, [this, seconds] { m_timeout->setValue(seconds); });
    }
    m_timeoutPresets->setMenu(presets);
    timeoutRow->addWidget(m_timeoutPresets);
    form->addRow(QStringLiteral("Таймаут:"), timeoutRow);
    m_timeoutHint = new QLabel(run);
    m_timeoutHint->setStyleSheet(QStringLiteral("color: gray;"));
    form->addRow(QString(), m_timeoutHint);

    m_background = new QCheckBox(QStringLiteral("Запустить и не ждать"), run);
    m_background->setIcon(icons::icon(QStringLiteral("command_background")));
    m_background->setProperty("dnoIconKey", QStringLiteral("command_background"));
    m_background->setToolTip(QStringLiteral(
        "Linux: процесс отделяется от SSH и продолжает работу после отключения. В результате будут PID и путь "
        "к журналу stdout/stderr. Отмена задания после запуска процесс не останавливает."));
    form->addRow(m_background);
    column->addWidget(run);

    auto *envBox = new QGroupBox(QStringLiteral("Переменные окружения"), panel);
    auto *envLayout = new QVBoxLayout(envBox);
    envLayout->setSpacing(4);
    m_envTable = new QTableWidget(0, 2, envBox);
    m_envTable->setHorizontalHeaderLabels({QStringLiteral("Имя"), QStringLiteral("Значение")});
    m_envTable->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Interactive);
    m_envTable->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
    m_envTable->setColumnWidth(0, 110);
    m_envTable->verticalHeader()->setVisible(false);
    m_envTable->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_envTable->setEditTriggers(QAbstractItemView::DoubleClicked | QAbstractItemView::EditKeyPressed |
                                QAbstractItemView::AnyKeyPressed);
    m_envTable->setMinimumHeight(110);
    envLayout->addWidget(m_envTable, 1);
    auto *envButtons = new QHBoxLayout;
    envButtons->setSpacing(4);
    m_envAdd = new QPushButton(QStringLiteral("Добавить"), envBox);
    m_envAdd->setAutoDefault(false);
    m_envRemove = new QPushButton(QStringLiteral("Удалить"), envBox);
    m_envRemove->setAutoDefault(false);
    envButtons->addWidget(m_envAdd);
    envButtons->addWidget(m_envRemove);
    envButtons->addStretch(1);
    envLayout->addLayout(envButtons);
    auto *envHint = new QLabel(QStringLiteral("Передаются скрипту через export."), envBox);
    envHint->setWordWrap(true);
    envHint->setStyleSheet(QStringLiteral("color: gray;"));
    envLayout->addWidget(envHint);
    column->addWidget(envBox, 1);
    return panel;
}

CustomCommand CustomCommandDialog::command() const
{
    CustomCommand command;
    for (int row = 0; row < m_envTable->rowCount(); ++row) {
        const QTableWidgetItem *nameItem = m_envTable->item(row, 0);
        const QTableWidgetItem *valueItem = m_envTable->item(row, 1);
        const QString name = nameItem ? nameItem->text().trimmed() : QString();
        const QString value = valueItem ? valueItem->text() : QString();
        if (!name.isEmpty() || !value.isEmpty())
            command.env.append({name, value});
    }
    command.script = editor()->toPlainText();
    command.desktopSession = m_environment->currentData().toBool();
    command.background = m_background->isChecked();
    command.timeout = m_timeout->value();
    return command;
}

void CustomCommandDialog::apply(const std::optional<CustomCommand> &stored)
{
    CustomCommand command = stored.value_or(CustomCommand{});
    if (!stored)
        command.timeout = m_defaultTimeout;
    editor()->setPlainText(command.script);
    editor()->moveCursor(QTextCursor::End);
    m_environment->setCurrentIndex(command.desktopSession ? 1 : 0);
    m_background->setChecked(command.background);
    m_timeout->setValue(command.timeout);
    m_envTable->blockSignals(true);
    m_envTable->setRowCount(0);
    for (const auto &[name, value] : command.env)
        appendEnvRow(name, value);
    m_envTable->blockSignals(false);
    updateState();
}

void CustomCommandDialog::updateState()
{
    const CustomCommand current = command();
    updateEnvButtons();
    m_timeoutHint->setText(QStringLiteral("= %1 на хост").arg(formatDuration(current.timeout)));
    updateHostsLabel();
    QStringList errors = current.errors();
    if (m_hosts.isEmpty())
        errors.prepend(QStringLiteral("нет хостов: отметьте их в дереве"));
    m_runButton->setEnabled(errors.isEmpty());
    // Пустой скрипт - обычное начальное состояние, это не ошибка.
    QStringList visible;
    for (const QString &error : std::as_const(errors))
        if (error != EmptyScriptError)
            visible.append(error);
    if (!visible.isEmpty()) {
        m_messageLabel->setText(visible.first().left(1).toUpper() + visible.first().mid(1));
        m_messageLabel->setStyleSheet(QStringLiteral("color: #d84315;"));
        return;
    }
    m_messageLabel->setStyleSheet(QStringLiteral("color: gray;"));
    if (!errors.isEmpty()) {
        m_messageLabel->setText(QStringLiteral("Введите команду, чтобы выполнить её."));
        return;
    }
    QStringList notes;
    if (current.desktopSession)
        notes.append(QStringLiteral("от пользователя рабочего стола"));
    if (current.background)
        notes.append(QStringLiteral("процесс продолжит работу после отключения SSH"));
    m_messageLabel->setText(notes.isEmpty() ? QStringLiteral("Ctrl+Enter - выполнить.")
                                            : QStringLiteral("Готово к запуску: %1.").arg(notes.join(QStringLiteral(", "))));
}

void CustomCommandDialog::updateHostsLabel()
{
    const int count = int(m_hosts.size());
    if (!count) {
        m_hostsLabel->setText(QStringLiteral("Хосты не выбраны - отметьте их в дереве"));
        m_hostsLabel->setToolTip(QString());
        return;
    }
    QString text;
    if (count == 1) {
        text = QStringLiteral("Выполнить на хосте %1").arg(hostTitle(m_hosts.first()));
    } else {
        QStringList names;
        for (int i = 0; i < qMin(3, count); ++i)
            names.append(hostTitle(m_hosts.at(i)));
        const QString more = count > 3 ? QStringLiteral(" и ещё %1").arg(count - 3) : QString();
        text = QStringLiteral("Выполнить на %1 %2: %3%4").arg(count).arg(pluralHostsLocative(count), names.join(QStringLiteral(", ")), more);
    }
    m_hostsLabel->setText(text);
    QStringList listed;
    for (int i = 0; i < qMin(40, count); ++i)
        listed.append(hostTitle(m_hosts.at(i)));
    if (count > 40)
        listed.append(QStringLiteral("… ещё %1").arg(count - 40));
    m_hostsLabel->setToolTip(listed.join(QLatin1Char('\n')));
}

int CustomCommandDialog::appendEnvRow(const QString &name, const QString &value)
{
    const int row = m_envTable->rowCount();
    m_envTable->insertRow(row);
    m_envTable->setItem(row, 0, new QTableWidgetItem(name));
    m_envTable->setItem(row, 1, new QTableWidgetItem(value));
    return row;
}

void CustomCommandDialog::addEnvRow()
{
    const int row = appendEnvRow();
    m_envTable->setCurrentCell(row, 0);
    m_envTable->editItem(m_envTable->item(row, 0));
}

void CustomCommandDialog::removeEnvRows()
{
    QList<int> rows;
    for (const QModelIndex &index : m_envTable->selectionModel()->selectedIndexes())
        if (!rows.contains(index.row()))
            rows.append(index.row());
    std::sort(rows.begin(), rows.end(), std::greater<int>());
    if (rows.isEmpty() && m_envTable->currentRow() >= 0)
        rows.append(m_envTable->currentRow());
    for (int row : rows)
        m_envTable->removeRow(row);
    updateState();
}

void CustomCommandDialog::updateEnvButtons()
{
    m_envRemove->setEnabled(m_envTable->currentRow() >= 0);
}

void CustomCommandDialog::openScript()
{
    const QString path = QFileDialog::getOpenFileName(this, QStringLiteral("Открыть скрипт"), QString(),
                                                      QStringLiteral("Скрипты (*.sh *.bash *.txt);;Все файлы (*)"));
    if (!path.isEmpty())
        openScriptFile(path);
}

void CustomCommandDialog::openScriptFile(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        QMessageBox::warning(this, QStringLiteral("Открыть скрипт"),
                             QStringLiteral("Не удалось прочитать файл:\n%1").arg(file.errorString()));
        return;
    }
    const QByteArray data = file.read(MaxScriptFileBytes + 1);
    if (data.size() > MaxScriptFileBytes) {
        QMessageBox::warning(this, QStringLiteral("Открыть скрипт"),
                             QStringLiteral("Файл больше 1 МиБ. Для таких скриптов используйте SFTP-шаг задачи."));
        return;
    }
    QStringDecoder decoder(QStringDecoder::Utf8, QStringDecoder::Flag::Stateless);
    QString text = decoder.decode(data);
    if (decoder.hasError()) {
        QMessageBox::warning(this, QStringLiteral("Открыть скрипт"),
                             QStringLiteral("Файл не в кодировке UTF-8 или не текстовый."));
        return;
    }
    if (text.startsWith(QChar(0xFEFF)))
        text.remove(0, 1);
    // Замена через курсор: прежний текст остаётся в Ctrl+Z.
    QTextCursor cursor = editor()->textCursor();
    cursor.select(QTextCursor::Document);
    cursor.insertText(text.replace(QStringLiteral("\r\n"), QStringLiteral("\n")));
    editor()->setFocus();
}

void CustomCommandDialog::insertParam(const QString &param)
{
    editor()->textCursor().insertText(param);
    editor()->setFocus();
}

void CustomCommandDialog::onRun()
{
    if (!m_runButton->isEnabled())
        return;
    if (!command().errors().isEmpty() || m_hosts.isEmpty()) {
        updateState();
        return;
    }
    accept();
}

void CustomCommandDialog::done(int result)
{
    // Ввод сохраняется и при отмене: окно откроется с тем же текстом.
    if (m_store) {
        m_store->draft = command();
        m_store->saveGeometry(saveGeometry());
    }
    QDialog::done(result);
}

} // namespace dno
