#include "ui/commands/ansibleimport.h"
#include "protocol/configfile.h"
#include "ui/common/viewstate.h"

#include "core/coreconnection.h"
#include "ui/commands/commandeditor.h"
#include "ui/commands/scripteditor.h"
#include "ui/commands/shellhighlight.h"

#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QComboBox>
#include <QDir>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QFile>
#include <QFileInfo>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QMimeData>
#include <QPushButton>
#include <QScrollArea>
#include <QSettings>
#include <QSplitter>
#include <QStringDecoder>
#include <QTabWidget>
#include <QTimer>
#include <QTreeWidget>
#include <QVBoxLayout>

namespace dno {

namespace {

const QString SettingsPrefix = QStringLiteral("ansible_import/");
const QString ExampleHint = QStringLiteral("Вставьте YAML, перетащите .yml файл или напишите tasks вручную. "
                                           "Пример: - name: Установить nginx / apt: {name: nginx}");

// Хранилище окна: тот же файл config.conf, что у вида окон (ViewState::fileName).
QSettings settingsStore()
{
    return QSettings(ViewState::fileName(), configfile::settingsFormat());
}

// Поле правой колонки формы: тянется до правого края, все поля одной ширины.
QWidget *narrow(QWidget *widget, int minWidth = 80)
{
    widget->setMinimumWidth(minWidth);
    widget->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    return widget;
}

// Путь первого .yml/.yaml файла в перетаскивании.
QString droppedYamlFile(const QMimeData *mime)
{
    if (!mime || !mime->hasUrls())
        return {};
    for (const QUrl &url : mime->urls()) {
        if (!url.isLocalFile())
            continue;
        const QString path = url.toLocalFile();
        if (path.endsWith(QLatin1String(".yml"), Qt::CaseInsensitive) || path.endsWith(QLatin1String(".yaml"), Qt::CaseInsensitive))
            return path;
    }
    return {};
}

QString commentText(const QString &text)
{
    QStringList lines = text.split(QLatin1Char('\n'));
    for (QString &line : lines)
        line.prepend(QStringLiteral("# "));
    return lines.join(QLatin1Char('\n'));
}

QString formatStep(const QJsonObject &step)
{
    // Шаг с типом; у sftp стрелка вместо «::».
    const QString type = step.value(QStringLiteral("type")).toString(QStringLiteral("ssh"));
    QString text = step.value(QStringLiteral("text")).toString();
    if (type == QLatin1String("sftp"))
        text.replace(QStringLiteral("::"), QStringLiteral(" => "));
    return QStringLiteral("[%1] %2").arg(type, text);
}

QString skipDetails(const QJsonObject &item)
{
    QString reason = item.value(QStringLiteral("reason")).toString();
    const QJsonObject source = item.value(QStringLiteral("source")).toObject();
    if (!source.isEmpty()) {
        QStringList path;
        for (const QJsonValue &part : source.value(QStringLiteral("block_path")).toArray())
            path.append(part.isString() ? part.toString() : QString::number(part.toInteger()));
        reason += QStringLiteral("\nИсточник: play #%1, %2 [%3], строка %4")
                      .arg(source.value(QStringLiteral("play_id")).toInteger())
                      .arg(source.value(QStringLiteral("section")).toString(QStringLiteral("tasks")), path.join(QLatin1Char('.')))
                      .arg(source.value(QStringLiteral("line")).toInteger());
    }
    return reason;
}

QString skipLine(const QJsonObject &item)
{
    return QStringLiteral("%1 [%2]: %3")
        .arg(item.value(QStringLiteral("task")).toString(QStringLiteral("?")),
             item.value(QStringLiteral("module")).toString(QStringLiteral("?")), skipDetails(item));
}

QStringList stringList(const QJsonValue &value)
{
    QStringList out;
    for (const QJsonValue &item : value.toArray())
        out.append(item.toString());
    return out;
}

} // namespace

// --- AnsibleOptions ------------------------------------------------------------------------

AnsibleOptions AnsibleOptions::normalized() const
{
    AnsibleOptions out = *this;
    static const QStringList privilegeValues{QStringLiteral("playbook"), QStringLiteral("sudo"), QStringLiteral("su"),
                                             QStringLiteral("none")};
    if (!privilegeValues.contains(out.privileges))
        out.privileges = QStringLiteral("playbook");
    if (out.whenMode != QLatin1String("inline") && out.whenMode != QLatin1String("comment"))
        out.whenMode = QStringLiteral("inline");
    if (out.unknownModules != QLatin1String("skip") && out.unknownModules != QLatin1String("todo"))
        out.unknownModules = QStringLiteral("skip");
    static const QStringList registerValues{QStringLiteral("comment"), QStringLiteral("fusion"), QStringLiteral("session")};
    if (!registerValues.contains(out.registerMode))
        out.registerMode = QStringLiteral("comment");
    if (out.stageDir.isEmpty())
        out.stageDir = QStringLiteral("/tmp");
    return out;
}

QJsonObject AnsibleOptions::toJson() const
{
    return QJsonObject{{QStringLiteral("privileges"), privileges},
                       {QStringLiteral("soften_errors"), softenErrors},
                       {QStringLiteral("when_mode"), whenMode},
                       {QStringLiteral("single_task"), singleTask},
                       {QStringLiteral("host_facts"), hostFacts},
                       {QStringLiteral("comments"), comments},
                       {QStringLiteral("handlers"), handlers},
                       {QStringLiteral("unknown_modules"), unknownModules},
                       {QStringLiteral("stage_dir"), stageDir},
                       {QStringLiteral("register_mode"), registerMode},
                       {QStringLiteral("normalize_dnf4"), normalizeDnf4}};
}

// --- AnsibleImportDialog -------------------------------------------------------------------

AnsibleImportDialog::AnsibleImportDialog(CoreConnection *connection, QWidget *parent)
    : QDialog(parent), m_connection(connection)
{
    setWindowFlags(windowFlags() | Qt::WindowMinimizeButtonHint | Qt::WindowMaximizeButtonHint);
    setSizeGripEnabled(true);
    m_result = QJsonObject{{QStringLiteral("tasks"), QJsonArray()},   {QStringLiteral("warnings"), QJsonArray()},
                           {QStringLiteral("info"), QJsonArray()},    {QStringLiteral("skipped"), QJsonArray()},
                           {QStringLiteral("errors"), QJsonArray()},  {QStringLiteral("stats"), QJsonObject()}};
    connect(this, &QDialog::finished, this, &AnsibleImportDialog::stopParse);

    setWindowTitle(QStringLiteral("Импорт Ansible"));
    setMinimumSize(600, 420);
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(8, 8, 8, 8);
    layout->setSpacing(4);

    auto *info = new QLabel(QStringLiteral("Вставьте YAML или перетащите .yml файл - разбор автоматический."));
    info->setWordWrap(true);
    info->setAlignment(Qt::AlignLeft | Qt::AlignTop);
    info->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Maximum);
    layout->addWidget(info);

    m_splitterV = new QSplitter(Qt::Vertical);

    // Автопарсинг с задержкой: превью обновляется само при вводе.
    m_checkTimer = new QTimer(this);
    m_checkTimer->setSingleShot(true);
    m_checkTimer->setInterval(500);
    connect(m_checkTimer, &QTimer::timeout, this, &AnsibleImportDialog::check);

    m_inputView = new ScriptEditor(nullptr, false, false);
    m_inputView->setLanguage(QStringLiteral("YAML"));
    m_input = m_inputView->editor();
    m_input->setPlaceholderText(ExampleHint);
    m_input->viewport()->installEventFilter(this);
    connect(m_input, &QPlainTextEdit::textChanged, this, &AnsibleImportDialog::scheduleCheck);

    setupOptionsPanel();
    auto *optionsScroll = new QScrollArea;
    optionsScroll->setWidgetResizable(true);
    optionsScroll->setFrameShape(QFrame::NoFrame);
    optionsScroll->setMinimumWidth(300);
    optionsScroll->setWidget(m_optionsBox);
    m_splitterH = new QSplitter(Qt::Horizontal);
    m_splitterH->addWidget(m_inputView);
    m_splitterH->addWidget(optionsScroll);
    m_splitterH->setStretchFactor(0, 1);
    m_splitterH->setStretchFactor(1, 0);
    // Настройки можно задвинуть сплиттером совсем.
    m_splitterH->setCollapsible(0, false);
    m_splitterH->setCollapsible(1, true);
    m_splitterH->setSizes({800, 250});
    m_splitterV->addWidget(m_splitterH);

    m_summary = new QLabel(QStringLiteral("Вставьте YAML - разбор автоматический."));
    m_summary->setWordWrap(true);
    m_summary->setAlignment(Qt::AlignLeft | Qt::AlignTop);
    m_summary->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Maximum);

    auto *tabs = new QTabWidget;
    m_preview = new QTreeWidget;
    m_preview->setHeaderLabels({QStringLiteral("Тип"), QStringLiteral("Задача / шаг"), QStringLiteral("Сведения")});
    m_preview->setRootIsDecorated(true);
    m_preview->setAlternatingRowColors(true);
    m_preview->setItemDelegateForColumn(1, new CommandPreviewDelegate(m_preview));
    m_preview->header()->setStretchLastSection(false);
    m_preview->header()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    m_preview->header()->setSectionResizeMode(1, QHeaderView::Stretch);
    m_preview->header()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    connect(m_preview, &QTreeWidget::currentItemChanged, this,
            [this](QTreeWidgetItem *current) { showPreviewItem(current); });

    auto *detailWidget = new QWidget;
    auto *detailLayout = new QVBoxLayout(detailWidget);
    detailLayout->setContentsMargins(0, 0, 0, 0);
    auto *detailRow = new QHBoxLayout;
    m_detailTitle = new QLabel(QStringLiteral("Выберите задачу или шаг"));
    m_detailTitle->setWordWrap(true);
    m_detailTitle->setTextFormat(Qt::PlainText);
    detailRow->addWidget(m_detailTitle, 1);
    m_copyStep = new QPushButton(QStringLiteral("Копировать"));
    m_copyStep->setAutoDefault(false);
    m_copyStep->setEnabled(false);
    connect(m_copyStep, &QPushButton::clicked, this, [this] { QApplication::clipboard()->setText(m_detail->toPlainText()); });
    detailRow->addWidget(m_copyStep);
    detailLayout->addLayout(detailRow);
    m_detailView = new ScriptEditor(nullptr, true, false);
    m_detail = m_detailView->editor();
    m_detail->setPlaceholderText(QStringLiteral("Здесь появится полный текст выбранного шага."));
    detailLayout->addWidget(m_detailView, 1);
    m_splitterPreview = new QSplitter(Qt::Horizontal);
    m_splitterPreview->addWidget(m_preview);
    m_splitterPreview->addWidget(detailWidget);
    m_splitterPreview->setChildrenCollapsible(false);
    m_splitterPreview->setSizes({400, 400});
    tabs->addTab(m_splitterPreview, QStringLiteral("Задачи"));

    auto *dumpBox = new QVBoxLayout;
    dumpBox->setContentsMargins(0, 0, 0, 0);
    auto *dumpRow = new QHBoxLayout;
    dumpRow->setContentsMargins(0, 0, 0, 0);
    auto *dumpHint = new QLabel(QStringLiteral("Полный результат: команды, параметры и замечания."));
    dumpHint->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Maximum);
    m_copyButton = new QPushButton(QStringLiteral("Копировать"));
    m_copyButton->setAutoDefault(false);
    m_copyButton->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Maximum);
    connect(m_copyButton, &QPushButton::clicked, this, [this] { QApplication::clipboard()->setText(m_dump->toPlainText()); });
    dumpRow->addWidget(dumpHint);
    dumpRow->addWidget(m_copyButton);
    dumpBox->addLayout(dumpRow);
    m_dumpView = new ScriptEditor(nullptr, true, false);
    m_dump = m_dumpView->editor();
    m_dump->setPlaceholderText(QStringLiteral("Здесь появится полный результат преобразования."));
    dumpBox->addWidget(m_dumpView);
    auto *dumpWidget = new QWidget;
    dumpWidget->setLayout(dumpBox);
    tabs->addTab(dumpWidget, QStringLiteral("Текст"));

    auto *bottomBox = new QVBoxLayout;
    bottomBox->setContentsMargins(0, 0, 0, 0);
    bottomBox->addWidget(m_summary);
    bottomBox->addWidget(tabs, 1);
    auto *bottomWidget = new QWidget;
    bottomWidget->setLayout(bottomBox);
    m_splitterV->addWidget(bottomWidget);
    m_splitterV->setSizes({220, 300});
    layout->addWidget(m_splitterV, 1);

    auto *buttons = new QHBoxLayout;
    buttons->addStretch(1);
    m_importButton = new QPushButton(QStringLiteral("Импорт"));
    m_importButton->setEnabled(false);
    connect(m_importButton, &QPushButton::clicked, this, &AnsibleImportDialog::importClicked);
    m_cancelButton = new QPushButton(QStringLiteral("Отмена"));
    connect(m_cancelButton, &QPushButton::clicked, this, &AnsibleImportDialog::reject);
    buttons->addWidget(m_importButton);
    buttons->addWidget(m_cancelButton);
    layout->addLayout(buttons);

    restoreGeometryState();
}

void AnsibleImportDialog::restoreGeometryState()
{
    // Размер окна и сплиттеры; старый ключ geometry (крупнее) уменьшается до 3/4.
    QSettings store = settingsStore();
    QVariant geometry = store.value(SettingsPrefix + QStringLiteral("geometry_compact"));
    const bool migrateSize = !geometry.isValid();
    if (migrateSize)
        geometry = store.value(SettingsPrefix + QStringLiteral("geometry"));
    if (geometry.isValid()) {
        if (!restoreGeometry(geometry.toByteArray()))
            resize(600, 420);
        else if (migrateSize)
            resize(qRound(width() * 0.75), qRound(height() * 0.75));
    } else {
        resize(600, 420);
    }
    for (const auto &[key, splitter] : {std::pair{QStringLiteral("splitter_h"), m_splitterH},
                                        std::pair{QStringLiteral("splitter_v"), m_splitterV},
                                        std::pair{QStringLiteral("splitter_preview"), m_splitterPreview}}) {
        const QVariant state = store.value(SettingsPrefix + key);
        if (state.isValid())
            splitter->restoreState(state.toByteArray());
    }
}

void AnsibleImportDialog::saveGeometryState()
{
    QSettings store = settingsStore();
    store.setValue(SettingsPrefix + QStringLiteral("geometry_compact"), saveGeometry());
    store.setValue(SettingsPrefix + QStringLiteral("splitter_h"), m_splitterH->saveState());
    store.setValue(SettingsPrefix + QStringLiteral("splitter_v"), m_splitterV->saveState());
    store.setValue(SettingsPrefix + QStringLiteral("splitter_preview"), m_splitterPreview->saveState());
}

void AnsibleImportDialog::accept()
{
    saveGeometryState();
    QDialog::accept();
}

void AnsibleImportDialog::reject()
{
    saveGeometryState();
    QDialog::reject();
}

void AnsibleImportDialog::setupOptionsPanel()
{
    // Строки «подпись слева + поле справа», поля тянутся на всю колонку.
    m_optionsBox = new QGroupBox(QStringLiteral("Преобразование"));
    m_optionsBox->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);
    m_optionsBox->setMinimumWidth(280);
    auto *boxLayout = new QVBoxLayout(m_optionsBox);
    boxLayout->setContentsMargins(8, 8, 8, 8);
    boxLayout->setSpacing(2);
    auto *form = new QFormLayout;
    form->setContentsMargins(0, 0, 0, 0);
    form->setSpacing(6);
    boxLayout->addLayout(form);
    boxLayout->addStretch(1);

    const AnsibleOptions saved = loadOptions();

    m_privileges = new QComboBox;
    m_privileges->addItem(QStringLiteral("Как в playbook"), QStringLiteral("playbook"));
    m_privileges->addItem(QStringLiteral("Всегда sudo"), QStringLiteral("sudo"));
    m_privileges->addItem(QStringLiteral("Всегда su"), QStringLiteral("su"));
    m_privileges->addItem(QStringLiteral("Запуск от root"), QStringLiteral("none"));
    m_privileges->setToolTip(QStringLiteral("Привилегии: кто выполняет шаги - как написано в playbook (become) или "
                                            "принудительно для всех шагов. «Запуск от root» - без повышения: шаги идут "
                                            "от пользователя подключения (подразумевается root)."));
    form->addRow(QStringLiteral("Привилегии:"), narrow(m_privileges));

    m_whenMode = new QComboBox;
    m_whenMode->addItem(QStringLiteral("Встроить в шаги"), QStringLiteral("inline"));
    m_whenMode->addItem(QStringLiteral("Комментарием"), QStringLiteral("comment"));
    m_whenMode->setToolTip(QStringLiteral("Проверки when: shell-проверки внутри шагов или только пометка комментарием "
                                          "(режим аудита)."));
    form->addRow(QStringLiteral("Проверки when:"), narrow(m_whenMode));

    const QString unknownTip = QStringLiteral("Модули без shell-эквивалента: пропустить или вставить шаг-заглушку для "
                                              "ручного выполнения.");
    m_unknownModules = new QComboBox;
    m_unknownModules->addItem(QStringLiteral("Пропустить"), QStringLiteral("skip"));
    m_unknownModules->addItem(QStringLiteral("Заглушка TODO"), QStringLiteral("todo"));
    m_unknownModules->setToolTip(unknownTip);
    auto *unknownCaption = new QLabel(QStringLiteral("Неизвестные модули:"));
    unknownCaption->setToolTip(unknownTip);
    unknownCaption->setWordWrap(true);
    form->addRow(unknownCaption, narrow(m_unknownModules));

    m_registerMode = new QComboBox;
    m_registerMode->addItem(QStringLiteral("Комментарий (безопасно)"), QStringLiteral("comment"));
    m_registerMode->addItem(QStringLiteral("Склейка в один блок"), QStringLiteral("fusion"));
    m_registerMode->addItem(QStringLiteral("Общий shell на задачу"), QStringLiteral("session"));
    m_registerMode->setToolTip(QStringLiteral("Переменные register и set_fact: как переносить в задачу. Комментарий - шаги "
                                              "с register комментируются. Склейка - цепочка в один блок. Общий shell - "
                                              "задача выполняется в persistent shell."));
    form->addRow(QStringLiteral("Переменные register:"), narrow(m_registerMode));

    m_softenErrors = new QCheckBox(QStringLiteral("Глушить ошибки"));
    m_softenErrors->setToolTip(QStringLiteral("ignore_errors и failed_when: false гасят ошибки шагов (|| true). Выкл - шаги "
                                              "без глушения."));
    form->addRow(m_softenErrors);

    m_singleTask = new QCheckBox(QStringLiteral("Слить в одну задачу"));
    m_singleTask->setToolTip(QStringLiteral("Весь playbook - одна задача. Выкл - задача на каждую задачу Ansible "
                                            "(в выбранную пишется только одиночный импорт)."));
    form->addRow(m_singleTask);

    m_hostFacts = new QCheckBox(QStringLiteral("Сведения о хосте"));
    m_hostFacts->setToolTip(QStringLiteral("Задача setup - шаг с выводом сведений о хосте. Выкл - пропуск как раньше."));
    form->addRow(m_hostFacts);

    m_comments = new QCheckBox(QStringLiteral("Комментарии к шагам"));
    m_comments->setToolTip(QStringLiteral("Шаги-подсказки (# handler, # when, # delegate_to). Выкл - убрать, команды "
                                          "не трогаем."));
    form->addRow(m_comments);

    m_handlers = new QCheckBox(QStringLiteral("Обработчики - вручную"));
    m_handlers->setToolTip(QStringLiteral("Handlers всегда пропускаются с причиной: notify/changed не моделируются."));
    m_handlers->setEnabled(false);
    form->addRow(m_handlers);

    m_normalizeDnf4 = new QCheckBox(QStringLiteral("Заменять dnf4 на dnf"));
    m_normalizeDnf4->setToolTip(QStringLiteral("Использовать штатную команду dnf для Ansible backend dnf4 в пакетных "
                                               "операциях и проверках ansible_pkg_mgr."));
    form->addRow(m_normalizeDnf4);

    m_stageDir = new QLineEdit;
    m_stageDir->setPlaceholderText(QStringLiteral("/tmp"));
    m_stageDir->setToolTip(QStringLiteral("Временный каталог на хосте для заливки файлов (copy, script, unarchive, patch)."));
    auto *stageCaption = new QLabel(QStringLiteral("Временный каталог:"));
    stageCaption->setToolTip(QStringLiteral("Каталог временных файлов на хосте для заливки (copy, script, unarchive, patch)."));
    stageCaption->setWordWrap(true);
    form->addRow(stageCaption, narrow(m_stageDir));

    applyOptions(saved);
    for (QComboBox *combo : {m_privileges, m_whenMode, m_unknownModules, m_registerMode})
        connect(combo, &QComboBox::currentIndexChanged, this, &AnsibleImportDialog::optionChanged);
    for (QCheckBox *check : {m_softenErrors, m_singleTask, m_hostFacts, m_comments, m_handlers, m_normalizeDnf4})
        connect(check, &QCheckBox::toggled, this, &AnsibleImportDialog::optionChanged);
    connect(m_stageDir, &QLineEdit::textChanged, this, &AnsibleImportDialog::optionChanged);
    // Полное текущее значение - в подсказку: длинные пункты в закрытом списке режутся.
    for (QComboBox *combo : {m_privileges, m_whenMode, m_unknownModules, m_registerMode}) {
        m_comboTips.insert(combo, combo->toolTip());
        connect(combo, &QComboBox::currentIndexChanged, this, [this, combo] { refreshComboTip(combo); });
        refreshComboTip(combo);
    }
}

void AnsibleImportDialog::refreshComboTip(QComboBox *combo)
{
    combo->setToolTip(QStringLiteral("%1\nСейчас: %2").arg(m_comboTips.value(combo), combo->currentText()));
}

AnsibleOptions AnsibleImportDialog::loadOptions() const
{
    QSettings store = settingsStore();
    auto get = [&store](const char *key, const QString &fallback) {
        return store.value(SettingsPrefix + QLatin1String(key), fallback).toString();
    };
    const QString one = QStringLiteral("1");
    AnsibleOptions options;
    options.privileges = get("privileges", QStringLiteral("playbook"));
    options.softenErrors = get("soften_errors", one) == one;
    options.whenMode = get("when_mode", QStringLiteral("inline"));
    options.singleTask = get("single_task", one) == one;
    options.hostFacts = get("host_facts", one) == one;
    options.comments = get("comments", one) == one;
    options.handlers = get("handlers", one) == one;
    options.normalizeDnf4 = get("normalize_dnf4", one) == one;
    options.unknownModules = get("unknown_modules", QStringLiteral("skip"));
    const QString stage = get("stage_dir", QStringLiteral("/tmp"));
    options.stageDir = stage.isEmpty() ? QStringLiteral("/tmp") : stage;
    options.registerMode = get("register_mode", QStringLiteral("comment"));
    return options.normalized();
}

void AnsibleImportDialog::saveOptions()
{
    const AnsibleOptions current = options();
    QSettings store = settingsStore();
    auto flag = [](bool value) { return value ? QStringLiteral("1") : QStringLiteral("0"); };
    store.setValue(SettingsPrefix + QStringLiteral("privileges"), current.privileges);
    store.setValue(SettingsPrefix + QStringLiteral("soften_errors"), flag(current.softenErrors));
    store.setValue(SettingsPrefix + QStringLiteral("when_mode"), current.whenMode);
    store.setValue(SettingsPrefix + QStringLiteral("single_task"), flag(current.singleTask));
    store.setValue(SettingsPrefix + QStringLiteral("host_facts"), flag(current.hostFacts));
    store.setValue(SettingsPrefix + QStringLiteral("comments"), flag(current.comments));
    store.setValue(SettingsPrefix + QStringLiteral("handlers"), flag(current.handlers));
    store.setValue(SettingsPrefix + QStringLiteral("normalize_dnf4"), flag(current.normalizeDnf4));
    store.setValue(SettingsPrefix + QStringLiteral("unknown_modules"), current.unknownModules);
    store.setValue(SettingsPrefix + QStringLiteral("stage_dir"), current.stageDir);
    store.setValue(SettingsPrefix + QStringLiteral("register_mode"), current.registerMode);
}

void AnsibleImportDialog::applyOptions(const AnsibleOptions &options)
{
    auto setCombo = [](QComboBox *combo, const QString &data) { combo->setCurrentIndex(qMax(combo->findData(data), 0)); };
    setCombo(m_privileges, options.privileges);
    setCombo(m_whenMode, options.whenMode);
    setCombo(m_unknownModules, options.unknownModules);
    setCombo(m_registerMode, options.registerMode);
    m_softenErrors->setChecked(options.softenErrors);
    m_singleTask->setChecked(options.singleTask);
    m_hostFacts->setChecked(options.hostFacts);
    m_comments->setChecked(options.comments);
    m_handlers->setChecked(options.handlers);
    m_normalizeDnf4->setChecked(options.normalizeDnf4);
    m_stageDir->setText(options.stageDir);
}

AnsibleOptions AnsibleImportDialog::options() const
{
    AnsibleOptions current;
    auto data = [](QComboBox *combo, const QString &fallback) {
        const QString value = combo->currentData().toString();
        return value.isEmpty() ? fallback : value;
    };
    current.privileges = data(m_privileges, QStringLiteral("playbook"));
    current.softenErrors = m_softenErrors->isChecked();
    current.whenMode = data(m_whenMode, QStringLiteral("inline"));
    current.singleTask = m_singleTask->isChecked();
    current.hostFacts = m_hostFacts->isChecked();
    current.comments = m_comments->isChecked();
    current.handlers = m_handlers->isChecked();
    current.normalizeDnf4 = m_normalizeDnf4->isChecked();
    current.unknownModules = data(m_unknownModules, QStringLiteral("skip"));
    const QString stage = m_stageDir->text().trimmed();
    current.stageDir = stage.isEmpty() ? QStringLiteral("/tmp") : stage;
    current.registerMode = data(m_registerMode, QStringLiteral("comment"));
    return current.normalized();
}

void AnsibleImportDialog::optionChanged()
{
    saveOptions();
    scheduleCheck();
}

QString AnsibleImportDialog::optionsSummary(const AnsibleOptions &options)
{
    // Отличия от значений по умолчанию одной строкой для сводки.
    QStringList parts;
    static const QHash<QString, QString> privilegeLabels{{QStringLiteral("sudo"), QStringLiteral("всегда sudo")},
                                                         {QStringLiteral("su"), QStringLiteral("всегда su")},
                                                         {QStringLiteral("none"), QStringLiteral("root (без повышения)")}};
    if (privilegeLabels.contains(options.privileges))
        parts.append(QStringLiteral("привилегии: %1").arg(privilegeLabels.value(options.privileges)));
    if (!options.softenErrors)
        parts.append(QStringLiteral("без глушения ошибок"));
    if (options.whenMode == QLatin1String("comment"))
        parts.append(QStringLiteral("when: только комментарием"));
    if (!options.singleTask)
        parts.append(QStringLiteral("поштучно"));
    if (!options.hostFacts)
        parts.append(QStringLiteral("без сведений о хосте"));
    if (!options.comments)
        parts.append(QStringLiteral("без комментариев"));
    if (!options.handlers)
        parts.append(QStringLiteral("без обработчиков"));
    if (!options.normalizeDnf4)
        parts.append(QStringLiteral("dnf4 сохранён"));
    if (options.unknownModules == QLatin1String("todo"))
        parts.append(QStringLiteral("неизвестное: заглушка TODO"));
    if (options.registerMode != QLatin1String("comment")) {
        const QString name = options.registerMode == QLatin1String("fusion")    ? QStringLiteral("склейка в блок")
                             : options.registerMode == QLatin1String("session") ? QStringLiteral("общий shell")
                                                                                : QString();
        parts.append(QStringLiteral("переменные register: %1").arg(name));
    }
    if (options.stageDir != QLatin1String("/tmp"))
        parts.append(QStringLiteral("врем. каталог: %1").arg(options.stageDir));
    return parts.isEmpty() ? QString() : QStringLiteral("Настройки: %1.").arg(parts.join(QStringLiteral("; ")));
}

void AnsibleImportDialog::scheduleCheck()
{
    ++m_revision;
    m_importButton->setEnabled(false);
    m_checkTimer->start();
}

QString AnsibleImportDialog::baseDir() const
{
    return m_droppedDir.isEmpty() ? QDir::currentPath() : m_droppedDir;
}

bool AnsibleImportDialog::loadYamlFile(const QString &path)
{
    QFile file(path);
    QString error;
    QString text;
    if (!file.open(QIODevice::ReadOnly)) {
        error = file.errorString();
    } else {
        QStringDecoder decoder(QStringDecoder::Utf8, QStringDecoder::Flag::Stateless);
        text = decoder.decode(file.read(qint64(MaxYamlChars + 1) * 4));
        if (decoder.hasError())
            error = QStringLiteral("файл не в кодировке UTF-8");
        else if (text.size() > MaxYamlChars)
            error = QStringLiteral("Файл превышает %1 символов").arg(MaxYamlChars);
    }
    if (!error.isEmpty()) {
        QMessageBox::warning(this, QStringLiteral("Ошибка"), QStringLiteral("Не удалось прочитать файл: %1").arg(error));
        return false;
    }
    // Переводы строк CRLF и CR приводятся к LF.
    text.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
    text.replace(QLatin1Char('\r'), QLatin1Char('\n'));
    m_input->setPlainText(text);
    m_droppedDir = QFileInfo(path).absoluteDir().absolutePath();
    scheduleCheck();
    return true;
}

bool AnsibleImportDialog::eventFilter(QObject *watched, QEvent *event)
{
    // Перетаскивание .yml/.yaml в поле ввода.
    if (watched == m_input->viewport()) {
        if (event->type() == QEvent::DragEnter || event->type() == QEvent::DragMove) {
            auto *drag = static_cast<QDragMoveEvent *>(event);
            if (!droppedYamlFile(drag->mimeData()).isEmpty()) {
                drag->acceptProposedAction();
                return true;
            }
        } else if (event->type() == QEvent::Drop) {
            auto *drop = static_cast<QDropEvent *>(event);
            const QString path = droppedYamlFile(drop->mimeData());
            if (!path.isEmpty()) {
                if (loadYamlFile(path))
                    drop->acceptProposedAction();
                return true;
            }
        }
    }
    return QDialog::eventFilter(watched, event);
}

void AnsibleImportDialog::check()
{
    // Один разбор за раз: правки во время разбора дают ещё один, а не очередь устаревших.
    if (m_parseClosed)
        return;
    m_importButton->setEnabled(false);
    m_summary->setText(QStringLiteral("Разбор YAML…"));
    if (m_parseInFlight) {
        m_parsePending = true;
        return;
    }
    m_parseRevision = m_revision;
    m_parsePending = false;
    m_parseInFlight = true;
    const int revision = m_revision;
    const QJsonObject body{{QStringLiteral("text"), m_input->toPlainText()},
                           {QStringLiteral("base_dir"), baseDir()},
                           {QStringLiteral("options"), options().toJson()}};
    m_connection->request(
        "POST", QStringLiteral("/commands/ansible-parse"), body, {}, this,
        [this, revision](const ApiResult &reply) {
            QJsonObject result = reply.object();
            if (!reply.ok)
                result = QJsonObject{{QStringLiteral("tasks"), QJsonArray()},   {QStringLiteral("warnings"), QJsonArray()},
                                     {QStringLiteral("info"), QJsonArray()},    {QStringLiteral("skipped"), QJsonArray()},
                                     {QStringLiteral("errors"), QJsonArray{QStringLiteral("Ошибка разбора: %1").arg(reply.message)}},
                                     {QStringLiteral("stats"), QJsonObject()}};
            parseFinished(revision, result);
        },
        60'000);
}

void AnsibleImportDialog::parseFinished(int revision, const QJsonObject &result)
{
    m_parseInFlight = false;
    if (m_parseClosed)
        return;
    if (revision == m_revision) {
        m_result = result;
        m_parsedRevision = m_revision;
        renderPreview();
        m_importButton->setEnabled(!result.value(QStringLiteral("tasks")).toArray().isEmpty() &&
                                   result.value(QStringLiteral("errors")).toArray().isEmpty());
    }
    if (m_parsePending)
        check();
}

void AnsibleImportDialog::stopParse()
{
    m_parseClosed = true;
    m_checkTimer->stop();
}

void AnsibleImportDialog::importClicked()
{
    // Перед импортом - разбор актуального текста.
    m_checkTimer->stop();
    if (m_parsedRevision != m_revision) {
        check();
        return;
    }
    if (m_result.value(QStringLiteral("tasks")).toArray().isEmpty() || !m_result.value(QStringLiteral("errors")).toArray().isEmpty())
        return;
    accept();
}

void AnsibleImportDialog::showPreviewItem(QTreeWidgetItem *current)
{
    // Полный текст хранится отдельно от короткого превью в дереве.
    const QVariantMap payload = current ? current->data(0, Qt::UserRole).toMap() : QVariantMap();
    ThemedHighlighter *highlighter = m_detail->highlighter();
    if (highlighter)
        highlighter->setDocument(nullptr);
    m_detail->setPlainText(payload.value(QStringLiteral("text")).toString());
    if (highlighter && payload.value(QStringLiteral("shell")).toBool()) {
        highlighter->setDocument(m_detail->document());
        highlighter->refreshTheme(m_detail->palette());
    }
    m_detailTitle->setText(payload.isEmpty() ? QStringLiteral("Выберите задачу или шаг")
                                             : payload.value(QStringLiteral("title")).toString());
    m_copyStep->setEnabled(!payload.value(QStringLiteral("text")).toString().isEmpty());
}

QString AnsibleImportDialog::fullResultText() const
{
    // Команды остаются полным shell-текстом; метаданные - комментарии.
    QStringList lines;
    for (const QJsonValue &value : m_result.value(QStringLiteral("tasks")).toArray()) {
        const QJsonObject task = value.toObject();
        lines.append(commentText(QStringLiteral("=== %1 ===").arg(task.value(QStringLiteral("name")).toString(QStringLiteral("Без имени")))));
        if (task.value(QStringLiteral("session")).toBool())
            lines.append(QStringLiteral("# Общий shell: переменные сохраняются между шагами"));
        const QStringList params = stringList(task.value(QStringLiteral("params")));
        for (int i = 0; i < params.size(); ++i)
            lines.append(commentText(QStringLiteral("%param%1% = %2").arg(i + 1).arg(params.at(i))));
        const QJsonArray steps = task.value(QStringLiteral("commands")).toArray();
        for (int i = 0; i < steps.size(); ++i) {
            const QJsonObject step = steps.at(i).toObject();
            const QString kind = step.value(QStringLiteral("type")).toString(QStringLiteral("ssh"));
            lines.append(QString());
            lines.append(commentText(QStringLiteral("Шаг %1 · %2").arg(i + 1).arg(kind.toUpper())));
            const QString text = step.value(QStringLiteral("text")).toString();
            if (kind == QLatin1String("ssh")) {
                lines.append(text);
            } else if (kind == QLatin1String("sftp") && text.contains(QStringLiteral("::"))) {
                const qsizetype split = text.indexOf(QStringLiteral("::"));
                lines.append(commentText(QStringLiteral("Источник: %1\nНазначение: %2").arg(text.left(split), text.mid(split + 2))));
            } else {
                lines.append(commentText(text));
            }
        }
        lines.append(QString());
    }
    for (const auto &[key, caption] : {std::pair{"errors", "Ошибки"}, std::pair{"warnings", "Предупреждения"},
                                       std::pair{"info", "Информация"}}) {
        const QStringList entries = stringList(m_result.value(QLatin1String(key)));
        if (entries.isEmpty())
            continue;
        lines.append(commentText(QStringLiteral("=== %1 (%2) ===").arg(QString::fromUtf8(caption)).arg(entries.size())));
        for (const QString &entry : entries)
            lines.append(commentText(entry));
        lines.append(QString());
    }
    const QJsonArray skipped = m_result.value(QStringLiteral("skipped")).toArray();
    if (!skipped.isEmpty()) {
        lines.append(commentText(QStringLiteral("=== Пропущено (%1) ===").arg(skipped.size())));
        for (const QJsonValue &item : skipped)
            lines.append(commentText(skipLine(item.toObject())));
    }
    QString text = lines.join(QLatin1Char('\n'));
    // Пробельные символы в конце убираются.
    qsizetype end = text.size();
    while (end > 0 && text.at(end - 1).isSpace())
        --end;
    text.truncate(end);
    return text;
}

QTreeWidgetItem *AnsibleImportDialog::previewEntry(QTreeWidgetItem *parent, const QString &kind, const QString &caption,
                                                   const QString &text, const QString &details, bool shell)
{
    auto *item = new QTreeWidgetItem(QStringList{kind, caption, details});
    item->setData(0, Qt::UserRole,
                  QVariantMap{{QStringLiteral("title"), details.isEmpty() ? kind : QStringLiteral("%1 · %2").arg(kind, details)},
                              {QStringLiteral("text"), text},
                              {QStringLiteral("shell"), shell}});
    item->setToolTip(1, caption.left(1000));
    if (shell)
        item->setFont(1, m_detail->font());
    if (parent)
        parent->addChild(item);
    else
        m_preview->addTopLevelItem(item);
    return item;
}

void AnsibleImportDialog::renderPreview()
{
    m_preview->clear();
    const QJsonObject stats = m_result.value(QStringLiteral("stats")).toObject();
    const QStringList errors = stringList(m_result.value(QStringLiteral("errors")));
    const QJsonArray tasks = m_result.value(QStringLiteral("tasks")).toArray();
    const QStringList warnings = stringList(m_result.value(QStringLiteral("warnings")));
    const QStringList info = stringList(m_result.value(QStringLiteral("info")));
    const QJsonArray skipped = m_result.value(QStringLiteral("skipped")).toArray();

    if (!errors.isEmpty()) {
        QString text = errors.join(QStringLiteral("; "));
        if (text.size() > 160)
            text = text.left(160) + QStringLiteral("…");
        m_summary->setText(QStringLiteral("Ошибки: ") + text +
                           (tasks.isEmpty() ? QString() : QStringLiteral(" Понято задач: %1.").arg(tasks.size())));
    } else {
        int paramsTotal = 0;
        for (const QJsonValue &task : tasks)
            paramsTotal += int(task.toObject().value(QStringLiteral("params")).toArray().size());
        const AnsibleOptions current = options();
        const QString registerLabel = current.registerMode == QLatin1String("comment")  ? QStringLiteral("переменные register: комментарий")
                                      : current.registerMode == QLatin1String("fusion") ? QStringLiteral("переменные register: склейка в блок")
                                      : current.registerMode == QLatin1String("session") ? QStringLiteral("переменные register: общий shell")
                                                                                         : QString();
        QString summary = QStringLiteral("Задач Ansible: %1, будет создано: %2 (шагов: %3, параметров: %4), пропущено: %5. %6.")
                              .arg(stats.value(QStringLiteral("ansible_tasks")).toInteger())
                              .arg(tasks.size())
                              .arg(stats.value(QStringLiteral("steps")).toInteger())
                              .arg(paramsTotal)
                              .arg(skipped.size())
                              .arg(registerLabel);
        const QString extra = optionsSummary(current);
        if (!extra.isEmpty())
            summary += QLatin1Char(' ') + extra;
        m_summary->setText(summary);
    }

    for (const QJsonValue &value : tasks) {
        const QJsonObject task = value.toObject();
        const QJsonArray commands = task.value(QStringLiteral("commands")).toArray();
        QStringList fullParts;
        for (int i = 0; i < commands.size(); ++i) {
            const QJsonObject step = commands.at(i).toObject();
            const QString type = step.value(QStringLiteral("type")).toString(QStringLiteral("ssh"));
            QString body = type == QLatin1String("ssh") ? step.value(QStringLiteral("text")).toString()
                                                        : QStringLiteral("# ") + formatStep(step).replace(QLatin1Char('\n'), QStringLiteral("\n# "));
            fullParts.append(QStringLiteral("# Шаг %1 · %2\n").arg(i + 1).arg(type.toUpper()) + body);
        }
        QTreeWidgetItem *top = previewEntry(nullptr, QStringLiteral("Задача"), task.value(QStringLiteral("name")).toString(QStringLiteral("Без имени")),
                                            fullParts.join(QStringLiteral("\n\n")),
                                            QStringLiteral("Шагов: %1").arg(commands.size()), true);
        top->setFont(1, font());
        QFont bold(font());
        bold.setBold(true);
        top->setFont(0, bold);
        if (task.value(QStringLiteral("session")).toBool())
            previewEntry(top, QStringLiteral("Shell"), QStringLiteral("Общая сессия"),
                         QStringLiteral("Все шаги выполняются в общем shell: переменные сохраняются между шагами."));
        for (int number = 1; number <= commands.size(); ++number) {
            const QJsonObject step = commands.at(number - 1).toObject();
            const QString type = step.value(QStringLiteral("type")).toString(QStringLiteral("ssh"));
            const QString text = step.value(QStringLiteral("text")).toString();
            const QString detail = QStringLiteral("#%1 · %2 стр.").arg(number).arg(text.count(QLatin1Char('\n')) + 1);
            if (type == QLatin1String("sftp")) {
                const qsizetype split = text.indexOf(QStringLiteral("::"));
                const QString transfer = split >= 0 ? QStringLiteral("Источник: %1\nНазначение: %2").arg(text.left(split), text.mid(split + 2))
                                                    : text;
                previewEntry(top, type, formatStep(step), transfer, detail);
            } else {
                previewEntry(top, type, text, text, detail, type == QLatin1String("ssh"));
            }
        }
        const QStringList params = stringList(task.value(QStringLiteral("params")));
        if (!params.isEmpty()) {
            QStringList numbered;
            for (int i = 0; i < params.size(); ++i)
                numbered.append(QStringLiteral("%param%1% = %2").arg(i + 1).arg(params.at(i)));
            previewEntry(top, QStringLiteral("Параметры"), numbered.join(QStringLiteral(", ")), numbered.join(QLatin1Char('\n')),
                         QStringLiteral("Всего: %1").arg(params.size()));
        }
        top->setExpanded(true);
    }

    auto group = [this](const QStringList &entries, const QString &kind, const QString &caption, const QString &childKind) {
        if (entries.isEmpty())
            return;
        QTreeWidgetItem *top = previewEntry(nullptr, kind, caption, entries.join(QStringLiteral("\n\n")), QString::number(entries.size()));
        for (const QString &entry : entries)
            previewEntry(top, childKind, entry, entry);
        top->setExpanded(true);
    };
    group(errors, QStringLiteral("Ошибки"), QStringLiteral("Импорт недоступен"), QStringLiteral("Ошибка"));
    group(warnings, QStringLiteral("Внимание"), QStringLiteral("Проверьте перед импортом"), QStringLiteral("Проверить"));
    group(info, QStringLiteral("Информация"), QStringLiteral("Преобразования и режимы"), QStringLiteral("Справка"));

    if (!skipped.isEmpty()) {
        QStringList lines;
        for (const QJsonValue &item : skipped)
            lines.append(skipLine(item.toObject()));
        QTreeWidgetItem *top = previewEntry(nullptr, QStringLiteral("Пропущено"), QStringLiteral("Не будет создано"),
                                            lines.join(QStringLiteral("\n\n")), QString::number(skipped.size()));
        for (const QJsonValue &value : skipped) {
            const QJsonObject item = value.toObject();
            previewEntry(top, item.value(QStringLiteral("module")).toString(QStringLiteral("?")),
                         item.value(QStringLiteral("task")).toString(QStringLiteral("?")), skipDetails(item), QStringLiteral("Вручную"));
        }
        top->setExpanded(true);
    }
    m_dump->setPlainText(fullResultText());
    m_copyButton->setEnabled(!m_dump->toPlainText().isEmpty());
    if (m_preview->topLevelItemCount()) {
        // Сразу код первого шага, а не пустая правая панель.
        QTreeWidgetItem *first = m_preview->topLevelItem(0);
        QTreeWidgetItem *selected = first;
        for (int i = 0; i < first->childCount(); ++i) {
            const QString kind = first->child(i)->text(0);
            if (kind == QLatin1String("ssh") || kind == QLatin1String("sftp")) {
                selected = first->child(i);
                break;
            }
        }
        m_preview->setCurrentItem(selected);
    }
}

QJsonArray AnsibleImportDialog::tasks() const
{
    // Служебные поля ansible_* нужны только превью и связи notify.
    QJsonArray cleaned;
    for (const QJsonValue &value : m_result.value(QStringLiteral("tasks")).toArray()) {
        QJsonObject task = value.toObject();
        for (const char *key : {"ansible_source", "ansible_name", "ansible_play", "ansible_notify", "ansible_listen",
                                "ansible_handler"})
            task.remove(QLatin1String(key));
        cleaned.append(task);
    }
    return cleaned;
}

QStringList AnsibleImportDialog::warnings() const
{
    return stringList(m_result.value(QStringLiteral("warnings")));
}

} // namespace dno
