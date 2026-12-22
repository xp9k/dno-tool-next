#include "ui/setup/setupwizard.h"
#include "core/sessionuser.h"
#include "protocol/paths.h"

#include "core/coreconnection.h"
#include "ui/common/credentialselector.h"
#include "ui/common/importwarnings.h"
#include "ui/commands/commandimport.h"
#include "ui/common/coredata.h"
#include "ui/hosts/deviceeditdialog.h"
#include "ui/main/devicetree.h"
#include "ui/common/icons.h"
#include "ui/hosts/iprangedialog.h"
#include "ui/scanner/ipscanner.h"
#include "ui/setup/setupwizardremote.h"
#include "ui/hosts/sshkeysdialog.h"
#include "ui/settings/migrationdialog.h"
#include "ui/settings/tlskeybox.h"
#include "ui/settings/veyonsettings.h"
#include "ui/settings/vncsettings.h"

#include <QButtonGroup>
#include <QCheckBox>
#include <QCloseEvent>
#include <QComboBox>
#include <QDesktopServices>
#include <QDialogButtonBox>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QFileDialog>
#include <QFormLayout>
#include <QFrame>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QRadioButton>
#include <QRegularExpression>
#include <QSpinBox>
#include <QStackedWidget>
#include <QTableWidget>
#include <QTextBrowser>
#include <QToolButton>
#include <QTimer>
#include <QTreeWidget>
#include <QUrl>
#include <QVBoxLayout>

#include <algorithm>
#include <functional>

namespace dno {

namespace {

// Справка «Логины и пароли» шага «Хосты»: порядок выбора учётных данных мастером.
const char *CredentialsHelpHtml = R"html(
<h3>Что такое данные для входа</h3>
<p>Данные для входа - это сохранённые логин и пароль, под которыми программа
входит на компьютеры по SSH. Таких наборов может быть несколько (например, root
и admin). Они создаются и меняются в окне «Данные для входа», которое открывает
кнопка справа от списка.</p>

<h3>Под каким логином программа входит на компьютер</h3>
<ul>
<li>Если у компьютера в колонке «Данные для входа» выбран набор, то под ним.</li>
<li>Если там «(наследовать)», то под данными для входа из блока «Настройки
входа по умолчанию». Обычно так и оставляют: одни данные для всех
компьютеров.</li>
<li>Если данные для входа по умолчанию не выбраны, программа пробует войти под
root по SSH-ключу. Это получится, только если ключ этого компьютера уже
установлен на хосте.</li>
</ul>
<p>Кроме пароля программа всегда пробует и SSH-ключ с шага «SSH-ключи».
Хватит любого из двух.</p>

<h3>Зачем нужен sudo</h3>
<p>Для установки программ и служб, а потом и для команд из списка, питания и
VNC нужны права администратора. Под root они есть сразу. Если вход идёт под
обычной учётной записью (например, admin), программа выполняет команды через
sudo с паролем из тех же данных для входа. Это происходит само, включать ничего
не нужно.</p>
<ul>
<li>У этой учётной записи на компьютере должны быть права sudo (группа wheel
или sudo).</li>
<li>Если sudo на компьютере работает без пароля (NOPASSWD), пароль в данных для
входа не нужен: хватит SSH-ключа.</li>
<li>Колонка «Sudo»: «Авто» - обычное поведение, «Нет» - исключение для
компьютера, где у учётной записи нет прав sudo. На таком компьютере программа
ничего не установит. После мастера это же исключение задаётся в окне хоста
галочкой «Не повышать права через sudo».</li>
</ul>

<h3>Частые случаи</h3>
<ul>
<li><b>На всех компьютерах одинаковый пароль root.</b> Добавьте данные для входа
с логином root и выберите их в блоке «Настройки входа по умолчанию». Колонки
«Данные для входа» и «Sudo» не трогайте.</li>
<li><b>На всех компьютерах одна учётная запись администратора (не root).</b>
То же самое, только с логином этой учётной записи. Колонку «Sudo» оставьте
«Авто».</li>
<li><b>На части компьютеров другой пароль.</b> Добавьте для них отдельные данные
для входа и выберите их у этих компьютеров в колонке «Данные для входа».</li>
<li><b>Новые компьютеры с заводским образом</b> (войти можно только под
учётной записью вроде teacher). Отметьте «Подготовку» на шаге «Сервисы»,
см. ниже.</li>
</ul>

<h3>Если выбрана «Подготовка»</h3>
<p>На каждом компьютере сначала выполняется подготовка (создание учётных записей,
пароль root, ключи), а затем установка остального.</p>
<ul>
<li><b>Подготовка</b> идёт под данными из поля «Данные для входа при подготовке»
шага «Подготовка» (заводская учётная запись). Если там ничего не выбрано - под
данными компьютера из колонки «Данные для входа», а если их нет, под данными
для входа по умолчанию.
Если вход не под root, подготовка идёт через sudo всегда, даже при «Нет» в
колонке «Sudo».</li>
<li><b>Всё остальное</b> программа ставит, уже входя под данными для входа по
умолчанию. Другие можно выбрать в поле «Данные для входа после подготовки»
галочкой «Другие».</li>
<li>Если подготовка на компьютере не удалась, остальное на нём не ставится.</li>
</ul>

<h3>Что сохранится после «Готово»</h3>
<ul>
<li>Данные для входа по умолчанию становятся общей настройкой программы: дальше
программа входит с ними на компьютеры так же, как описано выше.</li>
<li>Компьютеры сохраняются с теми значениями «Данные для входа» и «Sudo», что в
таблице.</li>
<li>Исключение - компьютеры, где подготовка прошла успешно: их прежние данные
для входа заменяются теми, под которыми ставилось остальное (значение «Sudo» не
меняется).
<ul>
<li>Без галочки «Другие» в колонке «Данные для входа» у них будет
«(наследовать)».</li>
<li>С «Другие» - данные, выбранные там.</li>
<li>Если отмечено ещё «Использовать эти данные в дальнейшем по умолчанию», они
становятся данными для входа по умолчанию, а у этих компьютеров будет
«(наследовать)».</li>
</ul>
</li>
</ul>
)html";

QFrame *line(QFrame::Shape shape)
{
    auto *separator = new QFrame;
    separator->setFrameShape(shape);
    separator->setStyleSheet(QStringLiteral("color: palette(mid);"));
    return separator;
}

QString escapeHtml(const QString &text)
{
    return text.toHtmlEscaped();
}

} // namespace

QList<WizardService> wizardServices()
{
    return {
        {QStringLiteral("prepare"), QStringLiteral("Подготовка"),
         QStringLiteral("Подготовка - подготовка заводских устройств (учётные записи, пароль и ключи root)")},
        {QStringLiteral("ssh"), QStringLiteral("SSH"), QString()},
        {QStringLiteral("packages"), QStringLiteral("Пакеты"), QString()},
        {QStringLiteral("veyon"), QStringLiteral("Veyon"), QString()},
        {QStringLiteral("vnc"), QStringLiteral("VNC"), QString()},
        {QStringLiteral("agent"), QStringLiteral("Агент"),
         QStringLiteral("Агент - агент хоста: сам присылает сведения и держит запись хоста в актуальном виде")},
    };
}

QList<WizardStep> wizardSteps()
{
    return {
        {QStringLiteral("migration"), QStringLiteral("Миграция"), QStringLiteral("Перенос данных прежней версии"),
         QStringLiteral("menu_import"), {}, {}},
        {QStringLiteral("intro"), QStringLiteral("Начало"), QStringLiteral("Мастер настройки DNO Tool"), QStringLiteral("menu_info"), {}, {}},
        {QStringLiteral("services"), QStringLiteral("Сервисы"), QStringLiteral("Устанавливаемые сервисы"), QStringLiteral("menu_settings"), {}, {}},
        {QStringLiteral("hosts"), QStringLiteral("Хосты"), QStringLiteral("Настройка списка хостов"), QStringLiteral("menu_hosts"), {}, {}},
        {QStringLiteral("commands"), QStringLiteral("Команды"), QStringLiteral("Загрузка команд"), QStringLiteral("menu_commands"), {}, {}},
        {QStringLiteral("local_ssh"), QStringLiteral("SSH-ключи"), QStringLiteral("Локальная машина: SSH-ключи"),
         QStringLiteral("key_exists"), QStringLiteral("local"), QStringLiteral("ssh")},
        {QStringLiteral("local_tls"), QStringLiteral("Ключ TLS"), QStringLiteral("Локальная машина: ключ TLS ядра"),
         QStringLiteral("shield"), QStringLiteral("local"), {}},
        {QStringLiteral("local_veyon"), QStringLiteral("Veyon"), QStringLiteral("Локальная машина: Veyon"),
         QStringLiteral("menu_veyon"), QStringLiteral("local"), QStringLiteral("veyon")},
        {QStringLiteral("local_vnc"), QStringLiteral("VNC-параметры"), QStringLiteral("Локальная машина: VNC"),
         QStringLiteral("menu_vnc"), QStringLiteral("local"), QStringLiteral("vnc")},
        {QStringLiteral("remote_prepare"), QStringLiteral("Подготовка"), QStringLiteral("Удалённые: подготовка устройств"),
         QStringLiteral("key_exists"), QStringLiteral("remote"), QStringLiteral("prepare")},
        {QStringLiteral("remote_packages"), QStringLiteral("Пакеты"), QStringLiteral("Удалённые: дополнительные пакеты"),
         QStringLiteral("menu_commands"), QStringLiteral("remote"), QStringLiteral("packages")},
        {QStringLiteral("remote_agent"), QStringLiteral("Агент"), QStringLiteral("Удалённые: агент хоста"),
         QStringLiteral("menu_hosts"), QStringLiteral("remote"), QStringLiteral("agent")},
        {QStringLiteral("remote"), QStringLiteral("Установка"), QStringLiteral("Удалённые: потоковая установка сервисов"),
         QStringLiteral("menu_sftp"), QStringLiteral("remote"), {}},
        {QStringLiteral("summary"), QStringLiteral("Готово"), QStringLiteral("Сводка и сохранение"), QStringLiteral("result_success"), {}, {}},
    };
}

QStringList activeWizardSteps(const QHash<QString, bool> &services, bool legacyData)
{
    QStringList result;
    for (const WizardStep &step : wizardSteps()) {
        if (step.sid == QLatin1String("migration") && !legacyData)
            continue;
        if (!step.requiresService.isEmpty() && !services.value(step.requiresService, false))
            continue;
        result.append(step.sid);
    }
    return result;
}

static WizardStep describeStep(const QString &sid)
{
    for (const WizardStep &step : wizardSteps()) {
        if (step.sid == sid)
            return step;
    }
    return {};
}

QLabel *wizardHint(const QString &text)
{
    auto *label = new QLabel(text);
    label->setWordWrap(true);
    label->setStyleSheet(QStringLiteral("color: gray;"));
    return label;
}

// --- Миграция -------------------------------------------------------------------------------

WizardMigrationPage::WizardMigrationPage(CoreConnection *connection, QWidget *parent) : WizardPage(parent)
{
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(24, 20, 24, 20);
    layout->setSpacing(10);
    layout->addWidget(new QLabel(QStringLiteral("Найдены данные прежней версии программы (dno-tool).")));
    layout->addWidget(wizardHint(QStringLiteral(
        "Отмеченное переносится в текущее хранилище кнопкой «Перенести» или при нажатии «Далее», следующие шаги покажут перенесённые "
        "хосты и задачи. Перенос выполняется сразу: «Отмена» мастера его не отменяет. Чтобы пропустить перенос, "
        "снимите все отметки. В столбце «Удалить файл» отметьте файлы прежней версии, которые больше не нужны: "
        "они удаляются после успешного переноса.")));
    m_widget = new MigrationWidget(connection, this);
    layout->addWidget(m_widget, 1);
    auto *buttons = new QHBoxLayout;
    buttons->addStretch();
    m_run = new QPushButton(icons::icon(QStringLiteral("menu_import")), QStringLiteral("Перенести"));
    m_run->setEnabled(false);
    buttons->addWidget(m_run);
    layout->addLayout(buttons);
    connect(m_run, &QPushButton::clicked, this, &WizardMigrationPage::runRequested);
    connect(m_widget, &MigrationWidget::stateChanged, this, [this] { m_run->setEnabled(m_widget->canRun()); });
    // Любая правка отметок или новый поиск - перенос снова нужен.
    connect(m_widget, &MigrationWidget::selectionChanged, this, [this] { m_dirty = true; });
    connect(m_widget, &MigrationWidget::migrated, this, [this] { m_dirty = false; });
}

bool WizardMigrationPage::pending() const
{
    return m_dirty && m_widget->hasSelection();
}

QString WizardMigrationPage::summaryHtml(const WizardContext &ctx) const
{
    return ctx.migrated ? QStringLiteral("выполнена") : QStringLiteral("не выполнялась");
}

// --- Хосты ----------------------------------------------------------------------------------

WizardHostsPage::WizardHostsPage(CoreConnection *connection, CoreData *data, QWidget *parent)
    : WizardPage(parent), m_connection(connection), m_data(data)
{
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(12, 12, 12, 12);
    layout->setSpacing(8);
    layout->addWidget(wizardHint(QStringLiteral(
        "Добавьте хосты любым удобным способом:\n"
        "• «Сканировать сеть» - автоматически найти хосты в заданном диапазоне IP.\n"
        "• «Добавить хост» - ввести один хост вручную.\n"
        "• «Добавить диапазон» - задать диапазон IP-адресов (CIDR или диапазон).\n"
        "• «Добавить папку» - создать группу для сортировки хостов.\n\n"
        "Перетаскивание (drag'n'drop):\n"
        "• Перетаскивайте хосты и папки внутри дерева, чтобы менять их расположение.\n"
        "• Бросьте элемент на папку - он станет её дочерним.\n"
        "• Чтобы добавить хосты в конкретную папку, выделите её перед добавлением.")));

    // Учётные данные по умолчанию задаются только здесь: при первом запуске окно учётных
    // данных открывается отсюда.
    auto *loginBox = new QGroupBox(QStringLiteral("Настройки входа по умолчанию"), this);
    auto *form = new QFormLayout(loginBox);
    m_credential = new CredentialSelector(data, true, QStringLiteral("(не выбраны)"), loginBox);
    m_credential->setToolTip(QStringLiteral(
        "Логин и пароль для хостов, у которых в колонке «Данные для входа» выбрано «(наследовать)».\n"
        "Кнопка справа открывает окно «Данные для входа»: там их можно создать и изменить."));
    form->addRow(QStringLiteral("Данные для входа:"), m_credential);
    auto *loginHint = new QLabel(QStringLiteral(
        "Для хостов со значением «(наследовать)» в колонке «Данные для входа». При входе не под root права "
        "повышаются через sudo с паролем из этих данных."), loginBox);
    loginHint->setWordWrap(true);
    loginHint->setStyleSheet(QStringLiteral("color: gray;"));
    auto *helpRow = new QHBoxLayout;
    m_help = new QToolButton(loginBox);
    m_help->setIcon(icons::icon(QStringLiteral("menu_info")));
    // Квадрат высотой с обычную кнопку шага, иконка почти во всю высоту.
    const int height = QPushButton(icons::icon(QStringLiteral("menu_info")), QStringLiteral("Логины и пароли")).sizeHint().height();
    m_help->setFixedSize(height, height);
    const int side = std::max(16, height - 6);
    m_help->setIconSize(QSize(side, side));
    m_help->setToolTip(QStringLiteral("Логины и пароли: как программа входит на компьютеры"));
    m_help->setAccessibleName(QStringLiteral("Логины и пароли"));
    connect(m_help, &QToolButton::clicked, this, &WizardHostsPage::showCredentialsHelp);
    helpRow->addWidget(loginHint, 1);
    helpRow->addWidget(m_help, 0, Qt::AlignVCenter);
    form->addRow(helpRow);
    layout->addWidget(loginBox);

    auto *buttons = new QHBoxLayout;
    m_scan = new QPushButton(icons::icon(QStringLiteral("menu_scanner")), QStringLiteral("Сканировать сеть"));
    connect(m_scan, &QPushButton::clicked, this, &WizardHostsPage::openScanner);
    buttons->addWidget(m_scan);
    m_addHost = new QPushButton(QStringLiteral("Добавить хост"));
    buttons->addWidget(m_addHost);
    m_addRange = new QPushButton(QStringLiteral("Добавить диапазон"));
    buttons->addWidget(m_addRange);
    m_addFolder = new QPushButton(QStringLiteral("Добавить папку"));
    buttons->addWidget(m_addFolder);
    m_clear = new QPushButton(QStringLiteral("Очистить"));
    connect(m_clear, &QPushButton::clicked, this, &WizardHostsPage::clearHosts);
    buttons->addWidget(m_clear);
    buttons->addStretch();
    layout->addLayout(buttons);

    m_tree = new DeviceTreeView(this);
    m_tree->setColumnsMode(data);
    m_tree->setSshPort(data->sshPort());
    layout->addWidget(m_tree, 1);
    // Добавление - в выделенную папку (у выделенного хоста - в его папку), иначе в корень.
    auto targetPath = [this] {
        QStandardItem *item = m_tree->treeModel()->itemFromIndex(m_tree->currentIndex().siblingAtColumn(0));
        if (!item)
            return QStringList();
        if (item->data(DeviceTreeView::KindRole).toString() != QLatin1String("folder"))
            item = item->parent();
        return item ? m_tree->pathOf(item) : QStringList();
    };
    connect(m_addHost, &QPushButton::clicked, this, [this, targetPath] { addHost(targetPath()); });
    connect(m_addRange, &QPushButton::clicked, this, [this, targetPath] { addRange(targetPath()); });
    connect(m_addFolder, &QPushButton::clicked, m_tree, &DeviceTreeView::addFolderToCurrent);
    connect(m_tree, &DeviceTreeView::addDeviceRequested, this, &WizardHostsPage::addHost);
    connect(m_tree, &DeviceTreeView::addRangeRequested, this, &WizardHostsPage::addRange);
    connect(m_tree, &DeviceTreeView::editHostRequested, this, &WizardHostsPage::editHost);
    // Окно учётных данных могло переименовать или удалить записи: подписи колонки перечитываются.
    connect(m_credential, &CredentialSelector::changed, m_tree, &DeviceTreeView::refreshCredentialLabels);
    connect(data, &CoreData::credentialsChanged, m_tree, &DeviceTreeView::refreshCredentialLabels);
}

void WizardHostsPage::onEnter(WizardContext &ctx)
{
    m_credential->refresh();
    m_credential->setCurrentIid(ctx.defaultCredentialIid);
    m_tree->refreshCredentialLabels();
}

void WizardHostsPage::collect(WizardContext &ctx)
{
    ctx.defaultCredentialIid = m_credential->currentIid();
    ctx.hosts = hostsData();
}

QString WizardHostsPage::summaryHtml(const WizardContext &ctx) const
{
    const int count = countHostsIn(ctx.hosts.isEmpty() ? hostsData() : ctx.hosts);
    QString name = QStringLiteral("не заданы");
    if (const std::optional<QJsonObject> credential = m_data->credential(ctx.defaultCredentialIid))
        name = CoreData::credentialLabel(*credential);
    QString text = QStringLiteral("<b>Хосты:</b> %1; данные для входа по умолчанию: %2").arg(count).arg(escapeHtml(name));
    // Шаг «Подготовка» может сделать учётные данные «после» учётными данными по умолчанию.
    if (ctx.services.value(QStringLiteral("prepare")) && ctx.prepare.value(QStringLiteral("after_as_default")).toBool()) {
        if (const std::optional<QJsonObject> after = m_data->credential(ctx.prepare.value(QStringLiteral("after_credential_iid")).toString())) {
            const QString afterName = CoreData::credentialLabel(*after);
            text += QStringLiteral("; при «Готово» данными для входа по умолчанию станут %1 (шаг «Подготовка»)").arg(escapeHtml(afterName));
        }
    }
    return text;
}

void WizardHostsPage::setData(const QJsonArray &tree)
{
    m_tree->loadSnapshot(tree);
    m_tree->refreshCredentialLabels();
}

QJsonArray WizardHostsPage::hostsData() const
{
    return m_tree->toApiTree();
}

int WizardHostsPage::countHosts() const
{
    return countHostsIn(hostsData());
}

int WizardHostsPage::countHostsIn(const QJsonArray &tree)
{
    int count = 0;
    for (const QJsonValue &value : tree) {
        const QJsonObject node = value.toObject();
        if (node.value(QStringLiteral("kind")).toString() == QLatin1String("host"))
            ++count;
        else
            count += countHostsIn(node.value(QStringLiteral("children")).toArray());
    }
    return count;
}

void WizardHostsPage::showCredentialsHelp()
{
    QDialog dialog(this);
    dialog.setWindowTitle(QStringLiteral("Как мастер выбирает логин и пароль"));
    dialog.resize(620, 640);
    auto *box = new QVBoxLayout(&dialog);
    auto *text = new QTextBrowser(&dialog);
    text->setOpenLinks(false);
    text->setHtml(QString::fromUtf8(CredentialsHelpHtml));
    box->addWidget(text, 1);
    auto *buttons = new QDialogButtonBox(&dialog);
    buttons->addButton(QStringLiteral("Закрыть"), QDialogButtonBox::RejectRole);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    box->addWidget(buttons);
    dialog.exec();
}

void WizardHostsPage::openScanner()
{
    // Своё окно сканера мастера: отмеченные хосты попадают в черновик, а не в список программы.
    IPScannerDialog dialog(m_connection, this);
    connect(&dialog, &IPScannerDialog::devicesExported, this, &WizardHostsPage::importDevices);
    dialog.exec();
}

void WizardHostsPage::importDevices(const QList<QJsonObject> &devices)
{
    QList<QJsonObject> hosts;
    const int port = m_data->sshPort();
    for (const QJsonObject &device : devices) {
        QJsonObject host{{QStringLiteral("name"), device.value(QStringLiteral("name"))},
                         {QStringLiteral("host"), device.value(QStringLiteral("host"))},
                         {QStringLiteral("port"), port}};
        if (!device.value(QStringLiteral("mac_address")).toString().isEmpty())
            host.insert(QStringLiteral("mac_address"), device.value(QStringLiteral("mac_address")));
        hosts.append(host);
    }
    QStandardItem *target = m_tree->importTargetFolder();
    m_tree->appendHostsTo(target, hosts);
    if (target != m_tree->localRoot())
        m_tree->setExpanded(target->index(), true);
}

void WizardHostsPage::addHost(const QStringList &folder)
{
    auto *dialog = new DeviceEditDialog(m_data, {}, this);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    connect(dialog, &DeviceEditDialog::submitted, this, [this, dialog, folder] {
        m_tree->appendHosts(folder, {dialog->values()});
        dialog->accept();
    });
    dialog->open();
}

void WizardHostsPage::addRange(const QStringList &folder)
{
    auto *dialog = new IpRangeDialog(m_data, this);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    connect(dialog, &QDialog::accepted, this, [this, dialog, folder] {
        const QList<QJsonObject> devices = dialog->devices(false);
        if (!devices.isEmpty())
            m_tree->appendHosts(folder, devices);
    });
    dialog->open();
}

void WizardHostsPage::editHost(const QString &iid)
{
    QStandardItem *item = m_tree->hostItem(iid);
    if (!item)
        return;
    const QJsonObject host = QJsonDocument::fromJson(item->data(DeviceTreeView::HostJsonRole).toByteArray()).object();
    auto *dialog = new DeviceEditDialog(m_data, host, this);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    connect(dialog, &DeviceEditDialog::submitted, this, [this, dialog, iid] {
        m_tree->updateHost(iid, dialog->values());
        dialog->accept();
    });
    dialog->open();
}

void WizardHostsPage::clearHosts()
{
    if (QMessageBox::question(this, QStringLiteral("Очистка хостов"), QStringLiteral("Удалить все хосты из дерева?"),
                              QMessageBox::Yes | QMessageBox::No, QMessageBox::No)
        == QMessageBox::Yes)
        m_tree->loadSnapshot({});
}

// --- Команды --------------------------------------------------------------------------------

WizardCommandsPage::WizardCommandsPage(CoreConnection *connection, QWidget *parent) : WizardPage(parent), m_connection(connection)
{
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(12, 12, 12, 12);
    layout->setSpacing(8);
    layout->addWidget(wizardHint(QStringLiteral(
        "Команды - это готовые задачи, которые вы потом запускаете на хостах: выполнить команду по SSH, передать файлы "
        "или выполнить что-то на своей машине.\n"
        "Загрузите готовый набор кнопкой «Загрузить с сервера» или своим файлом через «Загрузить из файла». "
        "Загруженный список показан ниже.")));
    auto *buttons = new QHBoxLayout;
    m_server = new QPushButton(QStringLiteral("Загрузить с сервера"));
    connect(m_server, &QPushButton::clicked, this, &WizardCommandsPage::loadFromServer);
    buttons->addWidget(m_server);
    m_file = new QPushButton(QStringLiteral("Загрузить из файла"));
    connect(m_file, &QPushButton::clicked, this, &WizardCommandsPage::loadFromFile);
    buttons->addWidget(m_file);
    buttons->addStretch();
    m_clear = new QPushButton(QStringLiteral("Очистить"));
    connect(m_clear, &QPushButton::clicked, this, &WizardCommandsPage::clearCommands);
    buttons->addWidget(m_clear);
    layout->addLayout(buttons);
    m_tree = new QTreeWidget;
    m_tree->setHeaderLabels({QStringLiteral("Имя"), QStringLiteral("Описание")});
    m_tree->header()->setSectionResizeMode(0, QHeaderView::Interactive);
    m_tree->header()->setSectionResizeMode(1, QHeaderView::Interactive);
    m_tree->header()->setStretchLastSection(false);
    m_tree->setColumnWidth(0, 300);
    m_tree->setColumnWidth(1, 300);
    layout->addWidget(m_tree, 1);
}

void WizardCommandsPage::collect(WizardContext &ctx)
{
    ctx.commandsLoaded = m_loaded;
    ctx.commands = m_commands;
}

QString WizardCommandsPage::summaryHtml(const WizardContext &) const
{
    return QStringLiteral("<b>Команды:</b> %1").arg(tasksCount());
}

void WizardCommandsPage::setData(const QJsonArray &commands)
{
    m_commands = commands;
    m_loaded = true;
    refreshTree();
}

int WizardCommandsPage::countTasks(const QJsonArray &tree)
{
    int count = 0;
    for (const QJsonValue &value : tree) {
        const QJsonObject item = value.toObject();
        if (item.contains(QStringLiteral("commands")))
            ++count;
        else if (item.size() == 1)
            count += countTasks(item.begin().value().toArray());
    }
    return count;
}

int WizardCommandsPage::tasksCount() const
{
    return m_loaded ? countTasks(m_commands) : 0;
}

void WizardCommandsPage::refreshTree()
{
    m_tree->clear();
    std::function<void(const QJsonArray &, QTreeWidgetItem *)> fill = [&](const QJsonArray &items, QTreeWidgetItem *parent) {
        for (const QJsonValue &value : items) {
            if (!value.isObject())
                continue;
            const QJsonObject item = value.toObject();
            if (item.contains(QStringLiteral("name")) && item.contains(QStringLiteral("commands"))) {
                auto *node = parent ? new QTreeWidgetItem(parent) : new QTreeWidgetItem(m_tree);
                node->setText(0, item.value(QStringLiteral("name")).toString());
                node->setText(1, item.value(QStringLiteral("description")).toString());
                node->setIcon(0, icons::icon(QStringLiteral("command")));
            } else if (item.size() == 1) {
                auto *node = parent ? new QTreeWidgetItem(parent) : new QTreeWidgetItem(m_tree);
                node->setText(0, item.begin().key());
                node->setIcon(0, icons::icon(QStringLiteral("folder")));
                if (item.begin().value().isArray())
                    fill(item.begin().value().toArray(), node);
            }
        }
    };
    fill(m_commands, nullptr);
}

void WizardCommandsPage::importContent(const QString &content, const QString &source)
{
    QJsonObject body{{QStringLiteral("content"), content}, {QStringLiteral("existing"), m_commands},
                     {QStringLiteral("source"), source}};
    m_connection->request("POST", QStringLiteral("/commands/import-preview"), body, {}, this, [this, body](const ApiResult &preview) mutable {
        if (!preview.ok) {
            QMessageBox::critical(this, QStringLiteral("Ошибка импорта"), preview.message);
            return;
        }
        const QJsonObject info = preview.object();
        CommandImportDialog dialog(info.value(QStringLiteral("stats")).toObject(), info.value(QStringLiteral("local_count")).toInt(), this);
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
        m_connection->request("POST", QStringLiteral("/commands/import"), body, {}, this, [this](const ApiResult &imported) {
            if (!imported.ok) {
                QMessageBox::critical(this, QStringLiteral("Ошибка импорта"), imported.message);
                return;
            }
            const QJsonObject result = imported.object();
            setData(result.value(QStringLiteral("tasks")).toArray());
            QMessageBox::information(this, QStringLiteral("Команды"),
                                     withImportWarnings(result.value(QStringLiteral("message")).toString(), result));
        });
    });
}

void WizardCommandsPage::loadFromServer()
{
    if (!m_server->isEnabled())
        return;
    m_server->setEnabled(false);
    m_connection->request(
        "POST", QStringLiteral("/commands/download"), QJsonValue(), {}, this,
        [this](const ApiResult &download) {
            m_server->setEnabled(true);
            const QJsonObject result = download.object();
            if (!download.ok) {
                QMessageBox::critical(this, QStringLiteral("Ошибка"), download.message);
                return;
            }
            if (!result.value(QStringLiteral("success")).toBool()) {
                if (result.value(QStringLiteral("error_code")).toString() == QLatin1String("certificate_verify_failed")) {
                    QMessageBox box(this);
                    box.setIcon(QMessageBox::Warning);
                    box.setWindowTitle(QStringLiteral("Не удалось загрузить команды"));
                    box.setTextFormat(Qt::PlainText);
                    box.setText(result.value(QStringLiteral("message")).toString());
                    box.setDetailedText(result.value(QStringLiteral("error")).toString());
                    box.setStandardButtons(QMessageBox::Close);
                    QPushButton *open = box.addButton(QStringLiteral("Открыть страницу загрузки"), QMessageBox::ActionRole);
                    box.exec();
                    if (box.clickedButton() == open)
                        sessionuser::openUrl(QUrl(result.value(QStringLiteral("manual_url")).toString()));
                } else {
                    QMessageBox::critical(this, QStringLiteral("Ошибка"), result.value(QStringLiteral("message")).toString());
                }
                return;
            }
            const QJsonValue tasks = result.value(QStringLiteral("data"));
            importContent(QString::fromUtf8(tasks.isArray() ? QJsonDocument(tasks.toArray()).toJson()
                                                            : QJsonDocument(tasks.toObject()).toJson()),
                          QString());
        },
        30'000);
}

void WizardCommandsPage::loadFromFile()
{
    const QString path = QFileDialog::getOpenFileName(this, QStringLiteral("Импортировать команды"), QString(),
                                                      QStringLiteral("JSON Files (*.json)"));
    if (path.isEmpty())
        return;
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        QMessageBox::critical(this, QStringLiteral("Ошибка импорта"), file.errorString());
        return;
    }
    importContent(QString::fromUtf8(file.readAll()), QFileInfo(path).fileName());
}

void WizardCommandsPage::clearCommands()
{
    if (QMessageBox::question(this, QStringLiteral("Очистка команд"), QStringLiteral("Удалить все команды из списка?"),
                              QMessageBox::Yes | QMessageBox::No, QMessageBox::No)
        != QMessageBox::Yes)
        return;
    m_tree->clear();
    m_commands = {};
    m_loaded = true;
}

// --- SSH-ключи --------------------------------------------------------------------------------

WizardSshPage::WizardSshPage(CoreConnection *connection, QWidget *parent) : WizardPage(parent), m_connection(connection)
{
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(12, 12, 12, 12);
    layout->setSpacing(8);
    layout->addWidget(wizardHint(QStringLiteral(
        "Используется существующий SSH-ключ по умолчанию.\n"
        "Если открытого ключа нет, он извлекается из закрытого.\n"
        "Установка ключей на удалённые хосты выполняется на шаге «Установка». Данные для входа (логин и пароль) "
        "задаются на шаге «Хосты».")));
    m_keys = new SshKeysWidget(connection, this);
    layout->addWidget(m_keys, 1);
}

void WizardSshPage::onEnter(WizardContext &)
{
    m_keys->reload();
}

QString WizardSshPage::selectedKeyName() const
{
    const int row = m_keys->table()->currentRow();
    const QJsonArray keys = m_keys->keys();
    if (row >= 0 && row < keys.size())
        return keys.at(row).toObject().value(QStringLiteral("name")).toString();
    return {};
}

void WizardSshPage::collect(WizardContext &ctx)
{
    // Ключ берёт ядро: открытый извлекается из закрытого, если его файла нет.
    ctx.sshPublicKey.clear();
    ctx.sshKeyError.clear();
    QString name = selectedKeyName();
    const int row = m_keys->table()->currentRow();
    if (m_keys->coreStore() && row >= 0 && row < m_keys->keys().size()) {
        // Имя файла пользователя ядру не передаётся: под ним в хранилище может лежать другой ключ.
        name = m_keys->keys().at(row).toObject().value(QStringLiteral("core_name")).toString();
        if (name.isEmpty()) {
            ctx.sshPrivateKeyPath.clear();
            ctx.sshKeyError = QStringLiteral("Выбранный ключ не доступен ядру: поставьте галочку «Доступно ядру».");
            return;
        }
    }
    bool done = false;
    QEventLoop loop;
    m_connection->request("POST", QStringLiteral("/setup/ssh-public"), QJsonObject{{QStringLiteral("name"), name}}, {}, this,
                          [&ctx, &done, &loop](const ApiResult &result) {
                              const QJsonObject reply = result.object();
                              ctx.sshPrivateKeyPath = reply.value(QStringLiteral("path")).toString();
                              if (result.ok && reply.value(QStringLiteral("ok")).toBool())
                                  ctx.sshPublicKey = reply.value(QStringLiteral("public_key")).toString();
                              else
                                  ctx.sshKeyError = result.ok ? reply.value(QStringLiteral("error")).toString() : result.message;
                              done = true;
                              loop.quit();
                          });
    if (!done)
        loop.exec();
}

QPair<bool, QString> WizardSshPage::validate(WizardContext &ctx)
{
    if (ctx.services.value(QStringLiteral("ssh"), true) && ctx.sshPublicKey.isEmpty())
        return {false, ctx.sshKeyError.isEmpty() ? QStringLiteral("Нет доступного закрытого SSH-ключа.") : ctx.sshKeyError};
    return {true, QString()};
}

QString WizardSshPage::summaryHtml(const WizardContext &ctx) const
{
    if (!ctx.services.value(QStringLiteral("ssh"), true))
        return QStringLiteral("SSH: не выбран");
    // Пара выбранного ключа (или ключа по умолчанию) на месте и совпадает.
    const QString name = selectedKeyName();
    for (const QJsonValue &value : m_keys->keys()) {
        const QJsonObject key = value.toObject();
        const bool chosen = name.isEmpty() ? key.value(QStringLiteral("is_default")).toBool()
                                           : key.value(QStringLiteral("name")).toString() == name;
        if (chosen)
            return key.value(QStringLiteral("pair_match")).toBool() ? QStringLiteral("SSH: ключи сгенерированы")
                                                                   : QStringLiteral("SSH: ключи отсутствуют");
    }
    return QStringLiteral("SSH: ключи отсутствуют");
}

// --- Ключ TLS -----------------------------------------------------------------------------------

WizardTlsPage::WizardTlsPage(CoreConnection *connection, QWidget *parent) : WizardPage(parent)
{
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(12, 12, 12, 12);
    layout->setSpacing(8);
    layout->addWidget(wizardHint(QStringLiteral(
        "• Встроенный ключ одинаков у всех копий этой сборки: любая из них сможет управлять вашими компьютерами. "
        "Свой ключ это исключает.\n"
        "• Если программа стоит на нескольких рабочих местах, создайте ключ на одном, сохраните его кнопкой «Экспорт…» "
        "и импортируйте на остальных.\n"
        "• Выберите ключ до шага «Установка»: kmsvnc получает его при установке. Ключ меняется сразу, «Отмена» "
        "мастера прежний не вернёт.")));
    m_box = new TlsKeyBox(connection, this);
    layout->addWidget(m_box);
    layout->addStretch(1);
}

void WizardTlsPage::onEnter(WizardContext &)
{
    m_box->clearStatus();
    m_box->reload();
}

QString WizardTlsPage::summaryHtml(const WizardContext &) const
{
    return escapeHtml(m_box->summary());
}

// --- Veyon ------------------------------------------------------------------------------------

WizardVeyonPage::WizardVeyonPage(CoreConnection *connection, QWidget *parent) : WizardPage(parent), m_connection(connection)
{
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(12, 12, 12, 12);
    layout->setSpacing(8);
    layout->addWidget(wizardHint(QStringLiteral(
        "Установите Veyon на эту машину, создайте пару ключей.\n"
        "Публичный ключ будет развёрнут на удалённых хостах на шаге «Установка».")));
    auto *container = new QVBoxLayout;
    container->setContentsMargins(0, 0, 0, 0);
    layout->addLayout(container, 1);
    setProperty("container", QVariant::fromValue(static_cast<void *>(container)));
}

void WizardVeyonPage::onEnter(WizardContext &)
{
    if (m_widget)
        return;
    // Виджет создаётся при первом показе шага: он сразу опрашивает veyon-cli.
    auto *container = static_cast<QVBoxLayout *>(property("container").value<void *>());
    m_widget = new VeyonConfigWidget(m_connection, this);
    m_widget->setDraftMode(true);
    container->addWidget(m_widget, 1);
}

void WizardVeyonPage::collect(WizardContext &ctx)
{
    if (!m_widget)
        return;
    ctx.veyonSettings = m_widget->draftSettings();
    ctx.veyonKeyName = m_widget->keyCombo()->currentText().trimmed();
}

QPair<bool, QString> WizardVeyonPage::validate(WizardContext &ctx)
{
    static const QRegularExpression keyName(QStringLiteral("^[A-Za-z0-9_][A-Za-z0-9_.\\-]{0,127}$"));
    if (!ctx.veyonKeyName.isEmpty() && !keyName.match(ctx.veyonKeyName).hasMatch())
        return {false, QStringLiteral("Недопустимое имя ключа Veyon.")};
    const QString address = ctx.veyonSettings.value(QStringLiteral("webapi_url")).toString();
    if (!address.isEmpty()) {
        const QUrl url(address);
        if ((url.scheme() != QLatin1String("http") && url.scheme() != QLatin1String("https")) || url.host().isEmpty())
            return {false, QStringLiteral("Укажите HTTP/HTTPS адрес Veyon WebAPI.")};
    }
    return {true, QString()};
}

QString WizardVeyonPage::summaryHtml(const WizardContext &) const
{
    if (!m_widget)
        return QStringLiteral("не настроен");
    return m_widget->isConfigured() ? QStringLiteral("настроен (ключи есть)") : QStringLiteral("ключи отсутствуют");
}

// --- VNC --------------------------------------------------------------------------------------

WizardVncPage::WizardVncPage(QWidget *parent) : WizardPage(parent)
{
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(12, 12, 12, 12);
    layout->setSpacing(8);
    layout->addWidget(wizardHint(QStringLiteral(
        "Укажите порт и пароль для управления экранами удалённых компьютеров.\n\n"
        "Позже их можно изменить в «Настройки VNC». Чтобы применить новый пароль на компьютерах, повторите установку на "
        "шаге «Установка».")));
    auto *container = new QVBoxLayout;
    container->setContentsMargins(0, 0, 0, 0);
    layout->addLayout(container, 1);
    setProperty("container", QVariant::fromValue(static_cast<void *>(container)));
}

void WizardVncPage::onEnter(WizardContext &ctx)
{
    if (!m_widget) {
        auto *container = static_cast<QVBoxLayout *>(property("container").value<void *>());
        m_widget = new VncConfigWidget(ctx.baseline.value(QStringLiteral("vnc")).toObject(), this);
        container->addWidget(m_widget, 1);
    }
    m_widget->showServer(QStringLiteral("Выбран %1. Изменить вариант можно на шаге «Сервисы».").arg(ctx.vncServer),
                         ctx.vncServer);
}

void WizardVncPage::collect(WizardContext &ctx)
{
    if (!m_widget)
        return;
    ctx.vncPort = m_widget->port();
    ctx.vncPassword = m_widget->password();
    ctx.vncPasswordLogin = m_widget->passwordLogin();
}

QPair<bool, QString> WizardVncPage::validate(WizardContext &ctx)
{
    if (ctx.vncPassword.contains(QChar(0)) || ctx.vncPassword.contains(QLatin1Char('\n')) || ctx.vncPassword.contains(QLatin1Char('\r')))
        return {false, QStringLiteral("Пароль VNC должен быть одной строкой без нулевых байтов.")};
    const bool needPassword = ctx.vncServer == QLatin1String("krfb")
                              || (ctx.vncServer == QLatin1String("kmsvnc") && ctx.vncPasswordLogin);
    if (needPassword && ctx.vncPassword.isEmpty())
        return {false, QStringLiteral("Для %1 задайте пароль. Пустой пароль разрешён только для x11vnc и для kmsvnc без входа по паролю.")
                           .arg(ctx.vncServer)};
    return {true, QString()};
}

QString WizardVncPage::summaryHtml(const WizardContext &ctx) const
{
    const int port = m_widget ? m_widget->port() : ctx.baseline.value(QStringLiteral("vnc")).toObject().value(QStringLiteral("vnc_port")).toInt(5900);
    const QString password = m_widget ? m_widget->password()
                                      : ctx.baseline.value(QStringLiteral("vnc")).toObject().value(QStringLiteral("vnc_password")).toString();
    return QStringLiteral("%1, порт %2%3").arg(ctx.vncServer).arg(port).arg(password.isEmpty() ? QStringLiteral(", без пароля")
                                                                                              : QStringLiteral(", с паролем"));
}

// --- Агент хоста -------------------------------------------------------------------------------

WizardAgentPage::WizardAgentPage(CoreConnection *connection, QWidget *parent)
    : WizardPage(parent), m_connection(connection)
{
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(24, 20, 24, 20);
    layout->setSpacing(10);
    layout->addWidget(wizardHint(QStringLiteral(
        "Агент хоста раз в такт (по умолчанию минута) сообщает ядру адрес и MAC компьютера; у хоста с отметкой "
        "«Агент обновляет адрес и MAC» (вкладка «Агент» свойств хоста) запись следует за ними. Агент подключается к этой машине сам, поэтому сервер агентов должен "
        "принимать подключения, а порт - быть доступен хостам. Установленный мастером агент сразу привязан к своему "
        "хосту. Агентами управляет окно «Настройки > Данные > Агенты хостов».")));
    m_status = new QLabel;
    m_status->setStyleSheet(QStringLiteral("font-weight: bold;"));
    m_status->setWordWrap(true);
    layout->addWidget(m_status);
    auto *form = new QFormLayout;
    m_port = new QSpinBox;
    m_port->setRange(1, 65535);
    m_port->setValue(8802);
    form->addRow(QStringLiteral("Порт сервера агентов:"), m_port);
    m_address = new QLineEdit;
    m_address->setPlaceholderText(QStringLiteral("Авто: адрес, по которому мастер подключился к хосту"));
    form->addRow(QStringLiteral("Адрес ядра для агентов:"), m_address);
    // Такт агент берёт из каждого ответа ядра: смена действует и на уже установленные агенты.
    m_interval = new QSpinBox;
    m_interval->setRange(10, 3600);
    m_interval->setValue(60);
    m_interval->setSuffix(QStringLiteral(" с"));
    m_interval->setToolTip(QStringLiteral("Как часто агент присылает отчёт. Действует и на установленные агенты"));
    form->addRow(QStringLiteral("Отчёт агента раз в:"), m_interval);
    layout->addLayout(form);
    m_enable = new QPushButton(QStringLiteral("Включить сервер агентов"));
    connect(m_enable, &QPushButton::clicked, this, &WizardAgentPage::enableServer);
    auto *row = new QHBoxLayout;
    row->addWidget(m_enable);
    row->addStretch(1);
    layout->addLayout(row);
    layout->addStretch(1);
    connect(connection, &CoreConnection::eventReceived, this, [this](const QJsonObject &event) {
        if (event.value(QStringLiteral("type")).toString() == QLatin1String("agents.server"))
            load();
    });
}

void WizardAgentPage::onEnter(WizardContext &)
{
    load();
}

void WizardAgentPage::load()
{
    m_connection->get(QStringLiteral("/agents"), this, [this](const ApiResult &result) {
        if (!result.ok) {
            m_status->setText(result.message);
            return;
        }
        apply(result.object());
    });
}

void WizardAgentPage::apply(const QJsonObject &document)
{
    const QJsonObject settings = document.value(QStringLiteral("settings")).toObject();
    const QJsonObject server = document.value(QStringLiteral("server")).toObject();
    m_running = server.value(QStringLiteral("running")).toBool();
    if (!m_port->hasFocus())
        m_port->setValue(settings.value(QStringLiteral("listen_port")).toInt(8802));
    if (!m_address->isModified())
        m_address->setText(settings.value(QStringLiteral("public_address")).toString());
    const bool scheduleEdited = scheduleModified();
    m_savedInterval = settings.value(QStringLiteral("interval_sec")).toInt(60);
    if (!scheduleEdited) {
        m_interval->setValue(m_savedInterval);
    }
    const QString error = server.value(QStringLiteral("error")).toString();
    m_status->setText(m_running ? QStringLiteral("Сервер агентов принимает подключения на порту %1.")
                                      .arg(server.value(QStringLiteral("port")).toInt())
                                : QStringLiteral("Сервер агентов выключен%1. Включите его, иначе агенты не установятся.")
                                      .arg(error.isEmpty() ? QString() : QStringLiteral(" (%1)").arg(error)));
    m_status->setStyleSheet(m_running ? QStringLiteral("font-weight: bold; color: #27ae60;")
                                      : QStringLiteral("font-weight: bold; color: #c0392b;"));
    m_enable->setText(m_running ? QStringLiteral("Применить") : QStringLiteral("Включить сервер агентов"));
    const bool manage = m_connection->canManageMachine();
    m_enable->setEnabled(manage);
    m_port->setEnabled(manage);
    m_interval->setEnabled(manage);
    m_address->setReadOnly(!manage);
    emit stateChanged();
}

void WizardAgentPage::enableServer()
{
    const QJsonObject body{{QStringLiteral("listen_enabled"), true},
                           {QStringLiteral("listen_port"), m_port->value()},
                           {QStringLiteral("public_address"), m_address->text().trimmed()},
                           {QStringLiteral("interval_sec"), m_interval->value()}};
    m_enable->setEnabled(false);
    m_connection->request("PATCH", QStringLiteral("/agents/settings"), body, {}, this,
                          [this](const ApiResult &result) {
                              m_enable->setEnabled(true);
                              if (!result.ok) {
                                  m_status->setText(result.message);
                                  m_status->setStyleSheet(QStringLiteral("font-weight: bold; color: #c0392b;"));
                                  return;
                              }
                              m_address->setModified(false);
                              m_savedInterval = m_interval->value();
                              apply(result.object());
                          },
                          60'000);
}

QPair<bool, QString> WizardAgentPage::validate(WizardContext &)
{
    if (!m_running)
        return {false, QStringLiteral("Сервер агентов не запущен: нажмите «Включить сервер агентов» или снимите сервис «Агент».")};
    // Частота, изменённая без «Применить», сохраняется при уходе с шага (сервер не перезапускается).
    if (scheduleModified() && m_connection->canManageMachine()) {
        const QJsonObject body{{QStringLiteral("interval_sec"), m_interval->value()}};
        m_savedInterval = m_interval->value();
        m_connection->request("PATCH", QStringLiteral("/agents/settings"), body, {}, this,
                              [this](const ApiResult &result) {
                                  if (result.ok)
                                      apply(result.object());
                                  else
                                      m_status->setText(result.message);
                              });
    }
    return {true, QString()};
}

bool WizardAgentPage::scheduleModified() const
{
    return m_interval->value() != m_savedInterval;
}

QString WizardAgentPage::summaryHtml(const WizardContext &) const
{
    const QString server = m_running ? QStringLiteral("сервер агентов на порту %1").arg(m_port->value())
                                     : QStringLiteral("сервер агентов не запущен");
    return QStringLiteral("%1, отчёт раз в %2 с").arg(server).arg(m_interval->value());
}

// --- Окно мастера -----------------------------------------------------------------------------

SetupWizardDialog::SetupWizardDialog(CoreConnection *connection, CoreData *data, QWidget *parent)
    : QDialog(parent), m_connection(connection), m_mainData(data)
{
    setSizeGripEnabled(true);
    setWindowTitle(QStringLiteral("Мастер настройки DNO Tool"));
    resize(960, 760);
    setMinimumSize(760, 520);
    // Все сервисы отмечены сразу.
    for (const WizardService &service : wizardServices())
        m_ctx.services.insert(service.key, true);
    // Черновик учётных данных и настроек: окно учётных данных и выбор работают с ним.
    m_draft = new CoreData(connection, this);
    m_draft->setDraft(true);
    m_draft->setSettings(data->settings());
    m_draft->setCredentials(data->credentialSet());
    buildUi();
    connect(connection, &CoreConnection::eventReceived, this, [this](const QJsonObject &event) {
        const QString type = event.value(QStringLiteral("type")).toString();
        if (type.startsWith(QLatin1String("setup.install.")))
            m_install->handleEvent(type, event.value(QStringLiteral("data")).toObject());
    });
    // Данные прежней версии найдены - первый шаг «Миграция». Найденное отмечается для переноса, только
    // если своих данных ещё нет: при повторном запуске мастера перенос не должен идти сам собой.
    MigrationWidget::requestDefaults(m_connection, this, [this](const ApiResult &defaults) {
        const QJsonObject info = defaults.object();
        if (defaults.ok && info.value(QStringLiteral("legacy_found")).toBool()) {
            m_ctx.legacyData = true;
            m_migration->migration()->setCheckFound(!info.value(QStringLiteral("has_data")).toBool());
            m_migration->migration()->setSource(info.value(QStringLiteral("source")).toString());
        }
        loadSnapshot();
    });
}

void SetupWizardDialog::loadSnapshot()
{
    m_connection->get(QStringLiteral("/setup/snapshot"), this, [this](const ApiResult &result) {
        if (!result.ok) {
            QMessageBox::critical(this, QStringLiteral("Мастер настройки"), result.message);
            return;
        }
        applySnapshot(result.object());
    });
}

void SetupWizardDialog::runMigration(int target)
{
    m_saving = true;
    updateButtons();
    m_migration->migration()->run([this, target](bool ok) {
        if (!ok) {
            m_saving = false;
            updateButtons();
            return;
        }
        m_ctx.migrated = true;
        m_migration->markDone();
        // Перенесённое уже в базе: снимок заново, чтобы шаги показали его, а «Готово» сверял ревизии
        // с базой после переноса.
        m_connection->get(QStringLiteral("/setup/snapshot"), this, [this, target](const ApiResult &result) {
            m_saving = false;
            if (!result.ok) {
                updateButtons();
                QMessageBox::critical(this, QStringLiteral("Мастер настройки"), result.message);
                return;
            }
            m_modeCache.clear();
            applySnapshot(result.object());
            if (target >= 0)
                transition(target);
        });
    });
}

void SetupWizardDialog::applySnapshot(const QJsonObject &snapshot)
{
    m_ctx.baseline = snapshot;
    m_draft->setCredentials(snapshot.value(QStringLiteral("credentials")).toObject());
    m_ctx.defaultCredentialIid = snapshot.value(QStringLiteral("credentials")).toObject().value(QStringLiteral("default_iid")).toString();
    const QJsonObject vnc = snapshot.value(QStringLiteral("vnc")).toObject();
    m_ctx.vncPort = vnc.value(QStringLiteral("vnc_port")).toInt(5900);
    m_ctx.vncPassword = vnc.value(QStringLiteral("vnc_password")).toString();
    m_ctx.vncPasswordLogin = vnc.value(QStringLiteral("vnc_password_login")).toBool(true);
    m_ctx.veyonSettings = snapshot.value(QStringLiteral("veyon")).toObject();
    // Ключ Veyon до открытия шага «Veyon» - сохранённый в настройках.
    m_ctx.veyonKeyName = m_ctx.veyonSettings.value(QStringLiteral("key_name")).toString();
    m_packages->setPackages(snapshot.value(QStringLiteral("packages")).toObject());
    const QJsonArray hosts = snapshot.value(QStringLiteral("hosts")).toArray();
    const QJsonArray commands = snapshot.value(QStringLiteral("commands")).toArray();
    m_ctx.mode = (!hosts.isEmpty() || !commands.isEmpty()) ? QStringLiteral("existing") : QStringLiteral("fresh");
    {
        const QSignalBlocker blockFresh(m_fresh), blockExisting(m_existing);
        m_fresh->setChecked(m_ctx.mode == QLatin1String("fresh"));
        m_existing->setChecked(m_ctx.mode == QLatin1String("existing"));
    }
    // Список VNC-серверов: у kmsvnc - версия пакета; выбор окна сохраняется, пока оно открыто.
    {
        const QSignalBlocker blocker(m_vncServerCombo);
        m_vncServerCombo->clear();
        for (const auto &[key, label] : VncConfigWidget::serverChoices(vnc.value(QStringLiteral("kmsvnc_version")).toString()))
            m_vncServerCombo->addItem(label, key);
        const int index = m_vncServerCombo->findData(m_ctx.vncServer);
        m_vncServerCombo->setCurrentIndex(index >= 0 ? index : 0);
        m_ctx.vncServer = m_vncServerCombo->currentData().toString();
    }
    updateVncGuide();
    // Шаг «Хосты» пишет учётные данные по умолчанию и тогда, когда его не открывали.
    m_hosts->onEnter(m_ctx);
    if (m_ctx.mode == QLatin1String("existing")) {
        m_hosts->setData(hosts);
        m_commands->setData(commands);
        updateExistingSummary();
    }
    m_loaded = true;
    rebuildNav();
    updateButtons();
    emit ready();
}

void SetupWizardDialog::buildUi()
{
    m_hosts = new WizardHostsPage(m_connection, m_draft);
    m_commands = new WizardCommandsPage(m_connection);
    m_ssh = new WizardSshPage(m_connection);
    m_tls = new WizardTlsPage(m_connection);
    m_veyon = new WizardVeyonPage(m_connection);
    m_vnc = new WizardVncPage;
    m_migration = new WizardMigrationPage(m_connection);
    connect(m_migration->migration(), &MigrationWidget::stateChanged, this, &SetupWizardDialog::updateButtons);
    connect(m_migration, &WizardMigrationPage::runRequested, this, [this] {
        if (!m_saving && m_loaded && !m_closing)
            runMigration(-1);
    });
    m_pages.insert(QStringLiteral("migration"), m_migration);
    m_pages.insert(QStringLiteral("intro"), buildIntroPage());
    m_pages.insert(QStringLiteral("services"), buildServicesPage());
    m_pages.insert(QStringLiteral("hosts"), m_hosts);
    m_pages.insert(QStringLiteral("commands"), m_commands);
    m_pages.insert(QStringLiteral("local_ssh"), m_ssh);
    m_pages.insert(QStringLiteral("local_tls"), m_tls);
    m_pages.insert(QStringLiteral("local_veyon"), m_veyon);
    m_pages.insert(QStringLiteral("local_vnc"), m_vnc);
    m_prepare = new WizardPreparePage(m_connection, m_draft);
    m_packages = new WizardPackagesPage;
    m_agent = new WizardAgentPage(m_connection);
    connect(m_agent, &WizardAgentPage::stateChanged, this, &SetupWizardDialog::updateButtons);
    m_install = new WizardInstallPage(m_connection, m_draft);
    m_install->setCollectCallback([this] { return collectAll(true); });
    connect(m_install, &WizardInstallPage::installStateChanged, this, [this](bool active) {
        updateButtons();
        // Закрытие, отложенное до конца прерванной установки.
        if (!active && m_closing) {
            m_closing = false;
            QDialog::reject();
        }
    });
    connect(m_connection, &CoreConnection::streamOpened, m_install, &WizardInstallPage::connectionRestored);
    m_pages.insert(QStringLiteral("remote_prepare"), m_prepare);
    m_pages.insert(QStringLiteral("remote_packages"), m_packages);
    m_pages.insert(QStringLiteral("remote_agent"), m_agent);
    m_pages.insert(QStringLiteral("remote"), m_install);
    m_pages.insert(QStringLiteral("summary"), buildSummaryPage());

    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    auto *header = new QFrame;
    header->setObjectName(QStringLiteral("wizardHeader"));
    header->setFrameShape(QFrame::NoFrame);
    header->setStyleSheet(QStringLiteral("background: palette(window);"));
    auto *headerLayout = new QHBoxLayout(header);
    headerLayout->setContentsMargins(16, 12, 16, 12);
    m_title = new QLabel;
    m_title->setStyleSheet(QStringLiteral("font-size: 14pt; font-weight: bold;"));
    headerLayout->addWidget(m_title);
    headerLayout->addStretch();
    m_counter = new QLabel;
    m_counter->setStyleSheet(QStringLiteral("color: gray;"));
    headerLayout->addWidget(m_counter);
    layout->addWidget(header);
    layout->addWidget(line(QFrame::HLine));

    // Навигация фиксированной ширины, граница - линия в 1 px.
    auto *central = new QWidget;
    auto *centralLayout = new QHBoxLayout(central);
    centralLayout->setContentsMargins(0, 0, 0, 0);
    centralLayout->setSpacing(0);
    m_nav = new QTreeWidget;
    m_nav->setHeaderHidden(true);
    m_nav->setFixedWidth(200);
    m_nav->setIconSize(QSize(20, 20));
    m_nav->setRootIsDecorated(false);
    m_nav->setIndentation(16);
    connect(m_nav, &QTreeWidget::currentItemChanged, this, [this](QTreeWidgetItem *current) {
        if (m_navSuppress || !current)
            return;
        const QString sid = current->data(0, Qt::UserRole).toString();
        if (sid.isEmpty() || !m_active.contains(sid) || !transition(int(m_active.indexOf(sid)))) {
            m_navSuppress = true;
            selectNav(currentSid());
            m_navSuppress = false;
        }
    });
    centralLayout->addWidget(m_nav);
    centralLayout->addWidget(line(QFrame::VLine));
    m_stack = new QStackedWidget;
    for (const WizardStep &step : wizardSteps())
        m_stackIndex.insert(step.sid, m_stack->addWidget(m_pages.value(step.sid)));
    centralLayout->addWidget(m_stack, 1);
    layout->addWidget(central, 1);
    layout->addWidget(line(QFrame::HLine));

    auto *buttonFrame = new QFrame;
    buttonFrame->setFrameShape(QFrame::NoFrame);
    auto *buttons = new QHBoxLayout(buttonFrame);
    buttons->setContentsMargins(16, 10, 16, 10);
    m_cancel = new QPushButton(QStringLiteral("Отмена"));
    connect(m_cancel, &QPushButton::clicked, this, &SetupWizardDialog::reject);
    buttons->addWidget(m_cancel);
    buttons->addStretch();
    m_back = new QPushButton(QStringLiteral("Назад"));
    connect(m_back, &QPushButton::clicked, this, &SetupWizardDialog::goBack);
    buttons->addWidget(m_back);
    m_next = new QPushButton(QStringLiteral("Далее"));
    connect(m_next, &QPushButton::clicked, this, &SetupWizardDialog::goNext);
    m_next->setDefault(true);
    buttons->addWidget(m_next);
    m_finish = new QPushButton(QStringLiteral("Готово"));
    connect(m_finish, &QPushButton::clicked, this, &SetupWizardDialog::finish);
    m_finish->setVisible(false);
    buttons->addWidget(m_finish);
    layout->addWidget(buttonFrame);
    rebuildNav();
    updateButtons();
}

QWidget *SetupWizardDialog::buildIntroPage()
{
    auto *page = new QWidget;
    auto *layout = new QVBoxLayout(page);
    layout->setContentsMargins(24, 20, 24, 20);
    layout->setSpacing(14);
    auto *intro = new QLabel(QStringLiteral(
        "Этот мастер поможет выполнить первоначальную настройку DNO Tool.\n"
        "Вы можете пройти все шаги или пропустить ненужные: настройки\n"
        "сохранятся после «Готово». Создание ключей и установка служб применяются сразу."));
    intro->setWordWrap(true);
    layout->addWidget(intro);

    // Место хранения: системные данные - только у программы, запущенной от администратора. У переносной
    // сборки выбора нет: данные всегда в папке программы.
    auto *storageBox = new QWidget;
    auto *storageLayout = new QVBoxLayout(storageBox);
    storageLayout->setContentsMargins(0, 0, 0, 0);
    storageLayout->setSpacing(layout->spacing());
    storageBox->setVisible(!paths::isPortable());
    layout->addWidget(storageBox);
    auto *storageLabel = new QLabel(QStringLiteral("Где хранить данные:"));
    storageLabel->setStyleSheet(QStringLiteral("font-weight: bold;"));
    storageLayout->addWidget(storageLabel);
    m_storageUser = new QRadioButton(QStringLiteral("Пользовательские данные (только для этого пользователя)"));
    m_storageSystem = new QRadioButton(QStringLiteral("Системные данные (общие: служба, веб-сервер, ноды)"));
    m_storageUser->setChecked(true);
    m_storageSystem->setEnabled(false);
    auto *storageGroup = new QButtonGroup(this);
    storageGroup->addButton(m_storageUser);
    storageGroup->addButton(m_storageSystem);
    storageLayout->addWidget(m_storageUser);
    storageLayout->addWidget(m_storageSystem);
    m_storageNote = new QLabel;
    m_storageNote->setWordWrap(true);
    m_storageNote->setStyleSheet(QStringLiteral("color: gray; padding-left: 20px;"));
    storageLayout->addWidget(m_storageNote);
    m_connection->get(QStringLiteral("/storage"), this, [this](const ApiResult &result) {
        if (!result.ok)
            return;
        m_storageInfo = result.object();
        const bool system = m_storageInfo.value(QStringLiteral("kind")).toString() == QLatin1String("system");
        const bool allowed = m_storageInfo.value(QStringLiteral("can_use_system")).toBool();
        m_storageSystem->setEnabled(allowed);
        m_storageUser->setEnabled(allowed || !system);
        (system ? m_storageSystem : m_storageUser)->setChecked(true);
        const QString systemDir = QDir::toNativeSeparators(m_storageInfo.value(QStringLiteral("system_dir")).toString());
        m_storageNote->setText((allowed ? QStringLiteral("Ключи SSH пользователя остаются в ~/.ssh. Веб-сервер и ноды "
                                                         "с пользовательскими данными работают, пока открыта программа.")
                                        : QStringLiteral("Системные данные - только при запуске программы от имени "
                                                         "администратора. Данные будут храниться в профиле пользователя."))
                               + QStringLiteral("\nСистемные данные: %1").arg(systemDir));
    });

    auto *modeLabel = new QLabel(QStringLiteral("Выберите режим:"));
    modeLabel->setStyleSheet(QStringLiteral("font-weight: bold;"));
    layout->addWidget(modeLabel);
    m_fresh = new QRadioButton(QStringLiteral("Чистая установка (начать с пустого списка)"));
    m_existing = new QRadioButton(QStringLiteral("Подхватить текущие настройки (хосты/команды)"));
    m_fresh->setChecked(true);
    auto *group = new QButtonGroup(this);
    group->addButton(m_fresh);
    group->addButton(m_existing);
    connect(group, &QButtonGroup::buttonClicked, this, [this](QAbstractButton *button) { onModeChanged(button == m_fresh); });
    layout->addWidget(m_fresh);
    layout->addWidget(m_existing);
    m_existingSummary = new QLabel;
    m_existingSummary->setWordWrap(true);
    m_existingSummary->setStyleSheet(QStringLiteral("color: gray; padding-left: 20px;"));
    m_existingSummary->setVisible(false);
    layout->addWidget(m_existingSummary);
    layout->addStretch();
    return page;
}

QWidget *SetupWizardDialog::buildServicesPage()
{
    auto *page = new QWidget;
    auto *layout = new QVBoxLayout(page);
    layout->setContentsMargins(24, 20, 24, 20);
    layout->setSpacing(14);
    auto *servicesLabel = new QLabel(QStringLiteral("Устанавливаемые сервисы:"));
    servicesLabel->setStyleSheet(QStringLiteral("font-weight: bold;"));
    layout->addWidget(servicesLabel);
    for (const WizardService &service : wizardServices()) {
        auto *check = new QCheckBox(service.introText.isEmpty() ? service.label + QStringLiteral(" - установка и настройка")
                                                                : service.introText);
        check->setChecked(m_ctx.services.value(service.key, true));
        connect(check, &QCheckBox::toggled, this, &SetupWizardDialog::onServicesChanged);
        m_serviceChecks.insert(service.key, check);
        if (service.key != QLatin1String("vnc")) {
            layout->addWidget(check);
            continue;
        }
        // Выбор VNC-сервера - в строке флажка VNC, пояснение к выбору - сразу под ней.
        auto *serverRow = new QHBoxLayout;
        serverRow->addWidget(check);
        m_vncServerCombo = new QComboBox;
        for (const auto &[key, label] : VncConfigWidget::serverChoices(QString()))
            m_vncServerCombo->addItem(label, key);
        m_vncServerCombo->setToolTip(QStringLiteral("Какой VNC-сервер установить на хосты"));
        connect(m_vncServerCombo, &QComboBox::currentIndexChanged, this, [this] {
            m_ctx.vncServer = m_vncServerCombo->currentData().toString();
            updateVncGuide();
        });
        serverRow->addWidget(m_vncServerCombo);
        serverRow->addStretch();
        layout->addLayout(serverRow);
        m_vncGuide = new QLabel;
        m_vncGuide->setWordWrap(true);
        m_vncGuide->setTextFormat(Qt::RichText);
        m_vncGuide->setContentsMargins(20, 0, 0, 0);
        layout->addWidget(m_vncGuide);
    }
    updateVncGuide();
    layout->addStretch();
    return page;
}

void SetupWizardDialog::updateVncGuide()
{
    if (!m_vncGuide)
        return;
    m_vncGuide->setText(VncConfigWidget::serverDescription(m_vncServerCombo->currentData().toString()));
    QCheckBox *vnc = m_serviceChecks.value(QStringLiteral("vnc"));
    m_vncGuide->setVisible(!vnc || vnc->isChecked());
}

QWidget *SetupWizardDialog::buildSummaryPage()
{
    auto *page = new QWidget;
    auto *layout = new QVBoxLayout(page);
    layout->setContentsMargins(24, 20, 24, 20);
    layout->setSpacing(10);
    auto *title = new QLabel(QStringLiteral("Проверьте данные перед сохранением"));
    title->setStyleSheet(QStringLiteral("font-size: 13pt; font-weight: bold;"));
    layout->addWidget(title);
    m_summary = new QLabel;
    m_summary->setWordWrap(true);
    m_summary->setTextFormat(Qt::RichText);
    layout->addWidget(m_summary);
    layout->addSpacing(12);
    m_saveRadio = new QRadioButton(QStringLiteral("Сохранить настройки и закрыть"));
    m_saveRadio->setChecked(true);
    layout->addWidget(m_saveRadio);
    m_skipRadio = new QRadioButton(QStringLiteral("Закрыть без сохранения"));
    layout->addWidget(m_skipRadio);
    layout->addStretch();
    return page;
}

void SetupWizardDialog::rebuildNav()
{
    m_navSuppress = true;
    m_nav->clear();
    m_active = activeWizardSteps(m_ctx.services, m_ctx.legacyData);
    static const QHash<QString, QString> groupTitles{{QStringLiteral("local"), QStringLiteral("Локальная машина")},
                                                     {QStringLiteral("remote"), QStringLiteral("Удалённые")}};
    QHash<QString, QTreeWidgetItem *> groups;
    for (const WizardStep &step : wizardSteps()) {
        if (!m_active.contains(step.sid))
            continue;
        QTreeWidgetItem *item = nullptr;
        if (step.group.isEmpty()) {
            item = new QTreeWidgetItem(m_nav, {step.navTitle});
        } else {
            QTreeWidgetItem *group = groups.value(step.group);
            if (!group) {
                // Группа - перед первым её шагом.
                group = new QTreeWidgetItem(m_nav, {groupTitles.value(step.group, step.group)});
                group->setFlags(Qt::ItemIsEnabled);
                QFont font = group->font(0);
                font.setBold(true);
                group->setFont(0, font);
                group->setIcon(0, icons::icon(QStringLiteral("folder")));
                groups.insert(step.group, group);
            }
            item = new QTreeWidgetItem(group, {step.navTitle});
        }
        item->setData(0, Qt::UserRole, step.sid);
        item->setIcon(0, icons::icon(step.iconKey));
    }
    m_nav->expandAll();
    m_navSuppress = false;
    if (m_current >= m_active.size())
        m_current = int(m_active.size()) - 1;
    showIndex(m_current);
}

void SetupWizardDialog::selectNav(const QString &sid)
{
    QTreeWidgetItem *root = m_nav->invisibleRootItem();
    for (int i = 0; i < root->childCount(); ++i) {
        QTreeWidgetItem *top = root->child(i);
        if (top->data(0, Qt::UserRole).toString() == sid) {
            m_nav->setCurrentItem(top);
            return;
        }
        for (int j = 0; j < top->childCount(); ++j) {
            if (top->child(j)->data(0, Qt::UserRole).toString() == sid) {
                m_nav->setCurrentItem(top->child(j));
                return;
            }
        }
    }
}

QString SetupWizardDialog::currentSid() const
{
    return m_current >= 0 && m_current < m_active.size() ? m_active.at(m_current) : QString();
}

WizardPage *SetupWizardDialog::page(const QString &sid) const
{
    return qobject_cast<WizardPage *>(m_pages.value(sid));
}

void SetupWizardDialog::showStep(const QString &sid)
{
    const int index = int(m_active.indexOf(sid));
    if (index >= 0)
        showIndex(index);
}

void SetupWizardDialog::showIndex(int index)
{
    m_current = index;
    const QString sid = currentSid();
    m_stack->setCurrentIndex(m_stackIndex.value(sid));
    m_navSuppress = true;
    selectNav(sid);
    m_navSuppress = false;
    m_title->setText(describeStep(sid).pageTitle);
    m_counter->setText(QStringLiteral("Шаг %1 из %2").arg(index + 1).arg(m_active.size()));
    updateButtons();
    if (WizardPage *wizardPage = page(sid)) {
        if (m_loaded)
            wizardPage->onEnter(m_ctx);
    }
    if (sid == QLatin1String("summary"))
        updateSummary();
}

bool SetupWizardDialog::collectPage(const QString &sid, bool validate)
{
    if (m_pageErrors.contains(sid)) {
        if (validate)
            QMessageBox::warning(this, QStringLiteral("Ошибка страницы"),
                                 QStringLiteral("Шаг «%1» не удалось открыть. Продолжение и сохранение недоступны, пока ошибка не устранена.")
                                     .arg(describeStep(sid).navTitle));
        return false;
    }
    WizardPage *wizardPage = page(sid);
    if (!wizardPage)
        return true;
    wizardPage->collect(m_ctx);
    if (validate) {
        const auto [ok, message] = wizardPage->validate(m_ctx);
        if (!ok) {
            QMessageBox::warning(this, QStringLiteral("Проверьте настройки"), message);
            return false;
        }
        if (!message.isEmpty())
            QMessageBox::information(this, QStringLiteral("Настройки"), message);
    }
    return true;
}

bool SetupWizardDialog::collectAll(bool validate)
{
    for (const QString &sid : std::as_const(m_active)) {
        if (!collectPage(sid, validate))
            return false;
    }
    return true;
}

bool SetupWizardDialog::installActive() const
{
    return m_install && m_install->installActive();
}

bool SetupWizardDialog::transition(int target)
{
    if (m_saving || !m_loaded || installActive() || m_closing)
        return false;
    // Назад - без проверки: иначе не вернуться на шаг, где исправляется причина отказа.
    const bool backward = target < m_current;
    if (!backward && currentSid() == QLatin1String("migration") && m_migration->pending()) {
        // Переход состоится после переноса; навигация пока остаётся на этом шаге.
        runMigration(target);
        return false;
    }
    if (!collectPage(currentSid(), !backward))
        return false;
    if (m_active.value(target) == QLatin1String("remote") && !collectAll(true))
        return false;
    showIndex(target);
    return true;
}

void SetupWizardDialog::goNext()
{
    if (m_current < m_active.size() - 1)
        transition(m_current + 1);
}

void SetupWizardDialog::goBack()
{
    if (m_current > 0)
        transition(m_current - 1);
}

void SetupWizardDialog::updateButtons()
{
    const bool last = m_current == m_active.size() - 1;
    const bool first = m_current == 0;
    const bool locked = m_saving || !m_loaded || installActive() || m_closing;
    m_back->setEnabled(!first && !locked);
    m_next->setVisible(!last);
    m_next->setEnabled(!locked && !m_pageErrors.contains(currentSid()));
    m_finish->setVisible(last);
    m_finish->setEnabled(!locked && !(QSet<QString>(m_active.begin(), m_active.end()) & m_pageErrors).size());
}

void SetupWizardDialog::updateSummary()
{
    if (!collectAll(false))
        return;
    const QString mode = m_ctx.mode == QLatin1String("fresh") ? QStringLiteral("Чистая установка") : QStringLiteral("Подхват текущих настроек");
    QString html;
    if (m_ctx.legacyData)
        html += QStringLiteral("<p><b>Миграция:</b> %1</p>").arg(m_migration->summaryHtml(m_ctx));
    html += QStringLiteral("<p><b>Режим:</b> %1</p><p>%2</p><p>%3</p>")
                .arg(mode, m_hosts->summaryHtml(m_ctx), m_commands->summaryHtml(m_ctx));
    html += m_ctx.services.value(QStringLiteral("ssh")) ? QStringLiteral("<p><b>SSH-ключи:</b> %1</p>").arg(m_ssh->summaryHtml(m_ctx))
                                                        : QStringLiteral("<p><b>SSH-ключи:</b> не выбран</p>");
    html += QStringLiteral("<p><b>Ключ TLS:</b> %1</p>").arg(m_tls->summaryHtml(m_ctx));
    html += m_ctx.services.value(QStringLiteral("veyon")) ? QStringLiteral("<p><b>Veyon:</b> %1</p>").arg(m_veyon->summaryHtml(m_ctx))
                                                          : QStringLiteral("<p><b>Veyon:</b> не выбран</p>");
    html += m_ctx.services.value(QStringLiteral("vnc")) ? QStringLiteral("<p><b>VNC:</b> %1</p>").arg(m_vnc->summaryHtml(m_ctx))
                                                        : QStringLiteral("<p><b>VNC:</b> не выбран</p>");
    if (m_ctx.services.value(QStringLiteral("prepare")))
        html += QStringLiteral("<p><b>Подготовка:</b> %1</p>").arg(m_prepare->summaryHtml(m_ctx));
    if (m_ctx.services.value(QStringLiteral("agent")))
        html += QStringLiteral("<p><b>Агент хоста:</b> %1</p>").arg(m_agent->summaryHtml(m_ctx));
    html += QStringLiteral("<p>%1</p>").arg(m_install->summaryHtml(m_ctx));
    html += QStringLiteral("<br><p>Нажмите «Готово», чтобы сохранить настройки.</p>");
    html += QStringLiteral("<p>Отмена отбрасывает черновик. Выполненные действия с ключами, службами и пакетами сохраняются.</p>");
    m_summary->setText(html);
}

void SetupWizardDialog::updateExistingSummary()
{
    m_existingSummary->setText(QStringLiteral("Текущие настройки:\n  • Хостов: %1\n  • Команд: %2")
                                   .arg(m_hosts->countHosts())
                                   .arg(m_commands->tasksCount()));
    m_existingSummary->setVisible(true);
}

void SetupWizardDialog::onModeChanged(bool fresh)
{
    const QString mode = fresh ? QStringLiteral("fresh") : QStringLiteral("existing");
    if (mode == m_ctx.mode)
        return;
    m_modeCache.insert(m_ctx.mode, {m_hosts->hostsData(), m_commands->commands()});
    QPair<QJsonArray, QJsonArray> data;
    if (m_modeCache.contains(mode))
        data = m_modeCache.value(mode);
    else if (!fresh)
        data = {m_ctx.baseline.value(QStringLiteral("hosts")).toArray(), m_ctx.baseline.value(QStringLiteral("commands")).toArray()};
    m_ctx.mode = mode;
    m_hosts->setData(data.first);
    m_commands->setData(data.second);
    m_existingSummary->setVisible(!fresh);
    if (!fresh)
        updateExistingSummary();
}

void SetupWizardDialog::onServicesChanged()
{
    for (auto it = m_serviceChecks.cbegin(); it != m_serviceChecks.cend(); ++it)
        m_ctx.services.insert(it.key(), it.value()->isChecked());
    m_vncServerCombo->setEnabled(m_ctx.services.value(QStringLiteral("vnc")));
    updateVncGuide();
    rebuildNav();
}

void SetupWizardDialog::finish()
{
    if (m_saving)
        return;
    if (installActive()) {
        QMessageBox::warning(this, QStringLiteral("Установка выполняется"),
                             QStringLiteral("Дождитесь завершения установки или нажмите «Прервать»."));
        return;
    }
    if (m_skipRadio->isChecked()) {
        reject();
        return;
    }
    if (!collectAll(true))
        return;
    QStringList cleared;
    if (WizardHostsPage::countHostsIn(m_ctx.baseline.value(QStringLiteral("hosts")).toArray()) && !m_hosts->countHosts())
        cleared << QStringLiteral("хосты");
    if (!m_ctx.baseline.value(QStringLiteral("commands")).toArray().isEmpty() && m_ctx.commands.isEmpty())
        cleared << QStringLiteral("команды");
    if (!cleared.isEmpty()
        && QMessageBox::question(this, QStringLiteral("Очистка данных"),
                                 QStringLiteral("Будут удалены существующие %1. Сохранить пустой список?").arg(cleared.join(QStringLiteral(", "))),
                                 QMessageBox::Yes | QMessageBox::No, QMessageBox::No)
               != QMessageBox::Yes)
        return;
    QJsonObject body{{QStringLiteral("fingerprint"), m_ctx.baseline.value(QStringLiteral("fingerprint"))},
                     {QStringLiteral("hosts_revision"), m_ctx.baseline.value(QStringLiteral("hosts_revision"))},
                     {QStringLiteral("commands_revision"), m_ctx.baseline.value(QStringLiteral("commands_revision"))},
                     {QStringLiteral("hosts"), m_ctx.hosts},
                     {QStringLiteral("commands"), m_ctx.commands},
                     {QStringLiteral("credentials"), wizardCredentialsBody(m_draft, m_ctx.defaultCredentialIid)}};
    // Подготовленные хосты получают учётные данные «после»; «Использовать в дальнейшем по
    // умолчанию» делает их учётными данными по умолчанию (план установки важнее шага).
    QJsonObject assignments;
    for (auto it = m_ctx.credentialAssignments.cbegin(); it != m_ctx.credentialAssignments.cend(); ++it)
        assignments.insert(it.key(), it.value());
    body.insert(QStringLiteral("credential_assignments"), assignments);
    const QJsonObject prepare = !m_ctx.installPrepare.isEmpty() ? m_ctx.installPrepare : m_ctx.prepare;
    if (m_ctx.services.value(QStringLiteral("prepare")) && prepare.value(QStringLiteral("after_as_default")).toBool())
        body.insert(QStringLiteral("after_default_credential"), prepare.value(QStringLiteral("after_credential_iid")).toString());
    if (m_ctx.services.value(QStringLiteral("veyon")) && !m_ctx.veyonSettings.isEmpty())
        body.insert(QStringLiteral("veyon"), m_ctx.veyonSettings);
    if (m_ctx.services.value(QStringLiteral("vnc")))
        body.insert(QStringLiteral("vnc"), QJsonObject{{QStringLiteral("port"), m_ctx.vncPort},
                                                       {QStringLiteral("password"), m_ctx.vncPassword},
                                                       {QStringLiteral("password_login"), m_ctx.vncPasswordLogin}});
    m_saving = true;
    updateButtons();
    m_connection->request("POST", QStringLiteral("/setup/commit"), body, {}, this, [this](const ApiResult &result) {
        m_saving = false;
        updateButtons();
        if (!result.ok) {
            QMessageBox::critical(this, QStringLiteral("Ошибка"), QStringLiteral("Не удалось сохранить настройки:\n%1").arg(result.message));
            return;
        }
        emit committed();
        const QString current = m_storageInfo.value(QStringLiteral("kind")).toString();
        const QString chosen = selectedStorage();
        if (!current.isEmpty() && chosen != current) {
            // Сохранённое мастером переносится в выбранное хранилище, программа перезапускается.
            moveToStorage(chosen, QStringLiteral("copy"));
            return;
        }
        accept();
    });
}

QString SetupWizardDialog::selectedStorage() const
{
    if (paths::isPortable())
        return m_storageInfo.value(QStringLiteral("kind")).toString();
    return m_storageSystem && m_storageSystem->isChecked() ? QStringLiteral("system") : QStringLiteral("user");
}

void SetupWizardDialog::moveToStorage(const QString &kind, const QString &transfer)
{
    m_connection->request(QByteArrayLiteral("PUT"), QStringLiteral("/storage/mode"),
                          QJsonObject{{QStringLiteral("kind"), kind}, {QStringLiteral("transfer"), transfer}}, {}, this,
                          [this, kind](const ApiResult &result) {
                              if (result.code == QLatin1String("conflict")) {
                                  if (QMessageBox::question(this, QStringLiteral("Место хранения"),
                                                            QStringLiteral("В выбранном хранилище уже есть данные. Заменить их?"))
                                      == QMessageBox::Yes) {
                                      moveToStorage(kind, QStringLiteral("replace"));
                                      return;
                                  }
                              } else if (!result.ok) {
                                  QMessageBox::warning(this, QStringLiteral("Место хранения"),
                                                       QStringLiteral("Настройки сохранены, но место хранения не изменено:\n%1")
                                                           .arg(result.message));
                              }
                              accept();
                          });
}

void SetupWizardDialog::reject()
{
    if (m_saving || m_closing)
        return;
    if (installActive()) {
        if (QMessageBox::question(this, QStringLiteral("Мастер настройки"),
                                  QStringLiteral("Остановить фоновые операции и отбросить черновик? Уже выполненные системные "
                                                 "действия сохранятся."),
                                  QMessageBox::Yes | QMessageBox::No, QMessageBox::No)
            != QMessageBox::Yes)
            return;
        // Окно закроется, когда ядро сообщит о конце прерванной установки.
        m_closing = true;
        m_cancel->setText(QStringLiteral("Остановка…"));
        m_cancel->setEnabled(false);
        updateButtons();
        m_install->abortInstall();
        // Ядро не ответило за 20 с: окно остаётся, как и в случае живых потоков.
        QTimer::singleShot(20'000, this, [this] {
            if (!m_closing)
                return;
            m_closing = false;
            m_cancel->setText(QStringLiteral("Отмена"));
            m_cancel->setEnabled(true);
            updateButtons();
            QMessageBox::warning(this, QStringLiteral("Завершение фоновых операций"),
                                 QStringLiteral("Фоновые операции ещё не завершились (установка, авторизация или диагностика Veyon).\n"
                                                "Подождите несколько секунд и закройте окно снова."));
        });
        return;
    }
    QDialog::reject();
}

void SetupWizardDialog::closeEvent(QCloseEvent *event)
{
    if (m_saving || m_closing) {
        event->ignore();
        return;
    }
    if (installActive()) {
        event->ignore();
        reject();
        return;
    }
    QDialog::closeEvent(event);
}

} // namespace dno
