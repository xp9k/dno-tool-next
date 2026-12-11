#include "ui/tools/remoteinstall.h"

#include "core/coreconnection.h"
#include "protocol/configfile.h"
#include "ui/common/hintlabel.h"
#include "ui/common/icons.h"
#include "ui/common/viewstate.h"
#include "ui/main/devicetree.h"
#include "ui/tools/partitionbar.h"
#include "ui/vnc/vncviewer.h"

#include <QApplication>
#include <QCheckBox>
#include <QCloseEvent>
#include <QComboBox>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QRegularExpression>
#include <QSettings>
#include <QSignalBlocker>
#include <QSplitter>
#include <QStackedWidget>
#include <QTime>
#include <QTimer>
#include <QToolButton>
#include <QTreeWidget>
#include <QUuid>
#include <QVBoxLayout>

#include <algorithm>

namespace dno {

namespace {

const QString titleText = QStringLiteral("Установка с ISO");

QString str(const QJsonObject &object, const char *key)
{
    return object.value(QLatin1String(key)).toString();
}

qint64 num(const QJsonObject &object, const char *key)
{
    return qint64(object.value(QLatin1String(key)).toDouble());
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

const QRegularExpression &passwordPattern()
{
    static const QRegularExpression pattern(QStringLiteral("^[A-Za-z0-9]{6,8}$"));
    return pattern;
}

} // namespace

QString RemoteInstallDialog::defaultPassword()
{
    return QStringLiteral(DNO_INSTALL_VNC_PASSWORD);
}

RemoteInstallDialog::RemoteInstallDialog(CoreConnection *connection, const QJsonArray &tree, QWidget *parent)
    : QDialog(parent), m_connection(connection)
{
    setWindowTitle(titleText);
    setMinimumWidth(760);
    resize(1220, 780);
    collectNames(tree, m_names);
    build(tree);
}

void RemoteInstallDialog::build(const QJsonArray &tree)
{
    setSizeGripEnabled(true);
    auto *outer = new QVBoxLayout(this);
    auto *intro = new HintLabel(QStringLiteral(
        "Установка системы на хост с образа ISO этого компьютера. Образ записывается в раздел хоста, хост "
        "загружается в установщик, а установку вы ведёте через окно экрана установщика (VNC). Хост должен быть "
        "в сети и доступен по SSH; установщик выходит в сеть тем же адресом."));
    intro->setWordWrap(true);
    outer->addWidget(intro);

    m_split = new QSplitter(Qt::Horizontal);
    auto *left = new QWidget;
    auto *leftLayout = new QVBoxLayout(left);
    leftLayout->setContentsMargins(0, 0, 0, 0);
    m_search = new QLineEdit;
    m_search->setPlaceholderText(QStringLiteral("Поиск хоста"));
    m_search->setClearButtonEnabled(true);
    m_hosts = new DeviceTreeView;
    m_hosts->setReadOnly(true);
    m_hosts->setSingleCheck(true);
    m_hosts->loadSnapshot(tree);
    m_hosts->setMinimumHeight(60);
    leftLayout->addWidget(m_search);
    leftLayout->addWidget(m_hosts, 1);
    connect(m_search, &QLineEdit::textChanged, m_hosts, &DeviceTreeView::applyFilter);
    m_split->addWidget(left);

    auto *right = new QWidget;
    auto *layout = new QVBoxLayout(right);
    layout->setContentsMargins(0, 0, 0, 0);
    auto *head = new QHBoxLayout;
    m_title = new QLabel(QStringLiteral("Отметьте хост в дереве"));
    QFont bold = m_title->font();
    bold.setBold(true);
    m_title->setFont(bold);
    head->addWidget(m_title);
    auto *refresh = new QToolButton;
    refresh->setIcon(icons::icon(QStringLiteral("menu_refresh")));
    refresh->setProperty("dnoIconKey", QStringLiteral("menu_refresh"));
    refresh->setToolTip(QStringLiteral("Проверить хост и прочитать разметку заново"));
    refresh->setAutoRaise(true);
    connect(refresh, &QToolButton::clicked, this, [this] { startInspect(); });
    head->addWidget(refresh);
    head->addStretch(1);
    m_progress = new QProgressBar;
    m_progress->setRange(0, 0);
    // Подпись хода («5,1 ГиБ из 5,3 ГиБ») помещается целиком.
    m_progress->setMinimumWidth(m_progress->fontMetrics().horizontalAdvance(QStringLiteral("9999 МиБ из 9999 МиБ")) + 32);
    m_progress->setMaximumWidth(m_progress->minimumWidth() + 120);
    m_progress->hide();
    head->addWidget(m_progress);
    layout->addLayout(head);
    m_hint = new HintLabel;
    m_hint->setWordWrap(true);
    layout->addWidget(m_hint);

    auto *isoBox = new QGroupBox(QStringLiteral("Образ ISO"));
    auto *isoLayout = new QVBoxLayout(isoBox);
    auto *isoRow = new QHBoxLayout;
    m_isoPath = new QLineEdit;
    m_isoPath->setPlaceholderText(QStringLiteral("Файл образа на этом компьютере (для загрузки с раздела хоста не нужен)"));
    auto *browse = new QPushButton(QStringLiteral("Обзор…"));
    browse->setAutoDefault(false);
    isoRow->addWidget(m_isoPath, 1);
    isoRow->addWidget(browse);
    isoLayout->addLayout(isoRow);
    m_isoInfo = new HintLabel;
    m_isoInfo->setWordWrap(true);
    isoLayout->addWidget(m_isoInfo);
    auto *topRow = new QHBoxLayout;
    topRow->addWidget(isoBox, 1);
    auto *prep = new QWidget;
    auto *prepLayout = new QVBoxLayout(prep);
    prepLayout->setContentsMargins(0, 6, 0, 0);
    prepLayout->addLayout(topRow);
    connect(browse, &QPushButton::clicked, this, &RemoteInstallDialog::browseIso);
    connect(m_isoPath, &QLineEdit::editingFinished, this, [this] {
        if (m_isoPath->text().trimmed() != str(m_iso, "path"))
            openIso(m_isoPath->text().trimmed());
    });

    auto *placeBox = new QGroupBox(QStringLiteral("Куда записать образ установщика"));
    auto *placeLayout = new QVBoxLayout(placeBox);
    auto *placeHint = new HintLabel(QStringLiteral("Только место для образа: диск для системы выбирается в установщике"));
    placeHint->setToolTip(QStringLiteral(
        "Здесь выбирается только место для образа, с которого загрузится установщик. Диск, на который ставится "
        "система, выбирается в самом установщике: его можно стереть целиком, если образ лежит на другом диске или "
        "загружен в память."));
    placeLayout->addWidget(placeHint);
    m_bars = new PartitionBarWidget;
    m_bars->setPlaceholder(QStringLiteral("Разметка появится после проверки хоста и выбора образа"));
    m_bars->setInteractive(false);
    placeLayout->addWidget(m_bars);
    m_targets = new QTreeWidget;
    m_targets->setRootIsDecorated(false);
    m_targets->setColumnCount(ColumnCount);
    m_targets->setHeaderLabels({QStringLiteral("Место"), QStringLiteral("Размер"), QStringLiteral("Примечание")});
    m_targets->header()->setSectionResizeMode(PlaceColumn, QHeaderView::ResizeToContents);
    m_targets->header()->setSectionResizeMode(SizeColumn, QHeaderView::ResizeToContents);
    m_targets->header()->setStretchLastSection(true);
    m_targets->setMinimumHeight(40);
    placeLayout->addWidget(m_targets, 1);
    prepLayout->addWidget(placeBox, 1);
    connect(m_targets, &QTreeWidget::currentItemChanged, this, [this](QTreeWidgetItem *item) {
        if (m_syncing)
            return;
        const QString key = item && !item->isDisabled() ? item->data(PlaceColumn, KeyRole).toString() : QString();
        if (key != m_targetKey) {
            m_targetKey = key;
            rebuildTargets();
        }
    });
    connect(m_bars, &PartitionBarWidget::segmentClicked, this, &RemoteInstallDialog::selectTarget);

    auto *setupBox = new QGroupBox(QStringLiteral("Установщик"));
    auto *form = new QFormLayout(setupBox);
    m_lang = new QComboBox;
    m_lang->addItem(QStringLiteral("Русский"), QStringLiteral("ru_RU"));
    m_lang->addItem(QStringLiteral("English"), QStringLiteral("en_US"));
    form->addRow(QStringLiteral("Язык:"), m_lang);
    m_password = new QLineEdit(defaultPassword());
    m_password->setMaxLength(8);
    m_password->setToolTip(QStringLiteral(
        "Пароль экрана установщика (VNC): от 6 до 8 латинских букв и цифр. Один на программу (значение по умолчанию "
        "задаётся при сборке), изменённый запоминается: окно, открытое заново, подключается с ним к экрану уже "
        "запущенного установщика."));
    form->addRow(QStringLiteral("Пароль VNC:"), m_password);
    m_reboot = new QCheckBox(QStringLiteral("Сразу перезагрузить хост"));
    m_reboot->setChecked(true);
    m_reboot->setToolTip(QStringLiteral("Без отметки установщик загрузится при следующей перезагрузке хоста"));
    form->addRow(QString(), m_reboot);
    m_ram = new QCheckBox(QStringLiteral("Образ в память (полная переустановка)"));
    m_ram->setToolTip(QStringLiteral("Установщик при загрузке копирует образ в память хоста и отключает раздел образа: "
                                     "диск с образом становится доступен для установки (без этого установщик его не "
                                     "предлагает). Сам раздел образа установщик не трогает: после установки его можно "
                                     "удалить редактором разделов. Только для живого образа; памяти нужно больше "
                                     "размера образа на 2 ГиБ."));
    form->addRow(QString(), m_ram);
    connect(m_ram, &QCheckBox::toggled, this, &RemoteInstallDialog::updateActions);

    topRow->addWidget(setupBox, 1);
    // Две страницы (шаги «Далее» и «Назад» ведёт окно-владелец): «Подготовка» (образ, установщик, место) и «Выполнение» (запуск и журнал).
    m_pages = new QStackedWidget;
    auto *job = new QWidget;
    auto *jobLayout = new QVBoxLayout(job);
    jobLayout->setContentsMargins(0, 6, 0, 0);
    m_pages->addWidget(prep);
    m_pages->addWidget(job);
    connect(m_pages, &QStackedWidget::currentChanged, this, &RemoteInstallDialog::navigationChanged);
    layout->addWidget(m_pages, 1);
    connect(m_password, &QLineEdit::textChanged, this, &RemoteInstallDialog::updateActions);
    connect(m_password, &QLineEdit::textChanged, this, &RemoteInstallDialog::savePassword);

    connect(m_lang, &QComboBox::currentIndexChanged, this, &RemoteInstallDialog::updateActions);

    auto *buttons = new QHBoxLayout;
    m_start = new QPushButton(icons::icon(QStringLiteral("ve_play")), QStringLiteral("Начать установку"));
    m_start->setProperty("dnoIconKey", QStringLiteral("ve_play"));
    m_start->setAutoDefault(false);
    m_viewer = new QPushButton(icons::icon(QStringLiteral("menu_vnc")), QStringLiteral("Экран установки"));
    m_viewer->setProperty("dnoIconKey", QStringLiteral("menu_vnc"));
    m_viewer->setAutoDefault(false);
    m_viewer->setToolTip(QStringLiteral("Окно VNC установщика на хосте"));
    m_cleanup = new QPushButton(QStringLiteral("Убрать пункт загрузки"));
    m_cleanup->setAutoDefault(false);
    m_cleanup->setToolTip(QStringLiteral("Убрать с хоста одноразовый пункт загрузки установщика и его файлы в /boot "
                                         "(если установку передумали запускать)"));
    buttons->addWidget(m_start);
    buttons->addWidget(m_viewer);
    buttons->addWidget(m_cleanup);
    // Почему «Начать установку» недоступна: строкой рядом с кнопками, а не только подсказкой кнопки.
    m_startReason = new HintLabel;
    m_startReason->setWordWrap(false);
    buttons->addWidget(m_startReason, 1);
    jobLayout->addLayout(buttons);
    connect(m_start, &QPushButton::clicked, this, [this] {
        if (isRunning() && m_runAction == QLatin1String("install"))
            m_connection->request("POST", QStringLiteral("/partitions/runs/%1/cancel").arg(m_runId), QJsonObject(), {},
                                  this, [](const ApiResult &) {});
        else
            askStart();
    });
    connect(m_viewer, &QPushButton::clicked, this, &RemoteInstallDialog::openViewer);
    connect(m_cleanup, &QPushButton::clicked, this, [this] {
        if (QMessageBox::question(this, windowTitle(),
                                  QStringLiteral("Убрать пункт загрузки установщика с хоста %1?").arg(hostName()))
            == QMessageBox::Yes)
            startCleanup();
    });

    m_journal = new QPlainTextEdit;
    m_journal->setReadOnly(true);
    m_journal->setMaximumBlockCount(500);
    m_journal->setPlaceholderText(QStringLiteral("Журнал установки"));
    m_journal->setMinimumHeight(30);
    jobLayout->addWidget(m_journal, 1);

    // Окну высоту не задаёт: при малой высоте поля сжимаются (без прокрутки).
    right->setMinimumHeight(1);
    left->setMinimumHeight(1);
    m_split->addWidget(right);
    m_split->setStretchFactor(0, 0);
    m_split->setStretchFactor(1, 1);
    m_split->setSizes({260, 960});
    outer->addWidget(m_split, 1);

    auto *bottom = new QHBoxLayout;
    m_status = new QLabel;
    bottom->addWidget(m_status, 1);
    auto *close = new QPushButton(QStringLiteral("Закрыть"));
    close->setAutoDefault(false);
    bottom->addWidget(close);
    m_closeButton = close;
    outer->addLayout(bottom);
    connect(close, &QPushButton::clicked, this, &RemoteInstallDialog::reject);

    m_hostTimer = new QTimer(this);
    m_hostTimer->setSingleShot(true);
    m_hostTimer->setInterval(300);
    connect(m_hostTimer, &QTimer::timeout, this, &RemoteInstallDialog::hostChanged);
    connect(m_hosts, &DeviceTreeView::checkedChanged, this, [this] {
        if (!m_syncing && m_hosts->singleCheckedIid() != m_iid)
            m_hostTimer->start();
    });

    m_settings = new QSettings(ViewState::fileName(), configfile::settingsFormat(), this);
    m_settings->beginGroup(QStringLiteral("remote_install"));
    const QByteArray split = m_settings->value(QStringLiteral("splitter")).toByteArray();
    if (!split.isEmpty())
        m_split->restoreState(split);
    const int lang = m_lang->findData(m_settings->value(QStringLiteral("lang")).toString());
    if (lang >= 0)
        m_lang->setCurrentIndex(lang);
    m_reboot->setChecked(m_settings->value(QStringLiteral("reboot"), true).toBool());
    m_ram->setChecked(m_settings->value(QStringLiteral("ram"), false).toBool());
    const QString kept = m_settings->value(QStringLiteral("password")).toString();
    if (passwordPattern().match(kept).hasMatch()) {
        const QSignalBlocker blocker(m_password);
        m_password->setText(kept);
    }
    const QString last = m_settings->value(QStringLiteral("iso")).toString();
    if (!last.isEmpty()) {
        m_isoPath->setText(last);
        // Прежний образ разбирается сразу, если ядро на связи (в тестах без ядра запроса нет).
        if (m_connection)
            QTimer::singleShot(0, this, [this, last] { openIso(last); });
    }
    updateActions();
}

int RemoteInstallDialog::currentPage() const
{
    return m_pages->currentIndex();
}

void RemoteInstallDialog::setPage(int page)
{
    m_pages->setCurrentIndex(page);
}

bool RemoteInstallDialog::canGoNext() const
{
    return currentPage() == PreparePage && !m_iid.isEmpty() && !isRunning();
}

void RemoteInstallDialog::goNext()
{
    if (canGoNext())
        setPage(JobPage);
}

void RemoteInstallDialog::goBack()
{
    // Во время установки страница «Выполнение» держит её ход.
    if (currentPage() == JobPage && !isRunning())
        setPage(PreparePage);
}

void RemoteInstallDialog::setEmbedded()
{
    setWindowFlags(Qt::Widget);
    setWindowState(Qt::WindowNoState);
    setSizeGripEnabled(false);
    if (layout())
        layout()->setContentsMargins(0, 0, 0, 0);
    // QDialog::showEvent иначе двигает виджет, как окно, к центру родителя.
    setAttribute(Qt::WA_Moved);
    // Минимальный размер задаёт окно-владелец; высоту инструмент не ограничивает.
    setMinimumSize(0, 1);
    m_closeButton->hide();
}

QString RemoteInstallDialog::hostName() const
{
    return m_names.value(m_iid, m_iid);
}

void RemoteInstallDialog::hostChanged()
{
    const QString iid = m_hosts->singleCheckedIid();
    if (iid == m_iid)
        return;
    if (isRunning()) {
        // Работа с прежним хостом идёт: выбор применится после неё.
        m_hostTimer->start();
        return;
    }
    m_iid = iid;
    m_support = {};
    m_targetsData = {};
    m_fingerprint.clear();
    m_targetKey.clear();
    m_vnc = {};
    m_installerFound = false;
    m_title->setText(iid.isEmpty() ? QStringLiteral("Отметьте хост в дереве") : hostName());
    rebuildTargets();
    if (!iid.isEmpty())
        attachOrInspect();
    updateActions();
}

void RemoteInstallDialog::attachOrInspect()
{
    // Сначала - не идёт ли на хосте установка, начатая раньше (окно закрывали или открывали в другой
    // программе): тогда окно подключается к ней, иначе хост проверяется заново.
    const QString iid = m_iid;
    const int request = ++m_attachRequest;
    m_status->setText(QStringLiteral("Проверка хоста…"));
    m_connection->request("POST", QStringLiteral("/partitions/runs/attach"), QJsonObject{{QStringLiteral("iid"), iid}}, {},
                          this, [this, iid, request](const ApiResult &result) {
                              if (request != m_attachRequest || iid != m_iid || isRunning())
                                  return;
                              const QJsonObject run = result.ok
                                  ? result.data.toObject().value(QStringLiteral("run")).toObject() : QJsonObject();
                              if (!run.isEmpty()) {
                                  adoptRun(run);
                                  return;
                              }
                              const QJsonObject installer = result.ok
                                  ? result.data.toObject().value(QStringLiteral("installer")).toObject() : QJsonObject();
                              if (!installer.isEmpty())
                                  adoptInstaller(installer);
                              startInspect();
                          });
}

void RemoteInstallDialog::adoptRun(const QJsonObject &run)
{
    const QJsonObject install = run.value(QStringLiteral("install")).toObject();
    m_reboot->setChecked(run.value(QStringLiteral("reboot")).toBool(true));
    if (!str(install, "address").isEmpty())
        m_vnc = QJsonObject{{QStringLiteral("address"), install.value(QStringLiteral("address"))},
                            {QStringLiteral("port"), install.value(QStringLiteral("port"))},
                            {QStringLiteral("password"), install.value(QStringLiteral("password"))}};
    setRunning(str(run, "run_id"), str(run, "action"));
    log(QStringLiteral("Установка на хост %1 уже идёт (начата раньше): окно подключено к ней").arg(hostName()));
    const QString phase = run.value(QStringLiteral("state")).toObject().value(QStringLiteral("phase")).toString();
    m_status->setText((phase.isEmpty() ? QStringLiteral("Установка") : phase) + QStringLiteral("…"));
    const QString stage = str(install, "stage");
    if (stage == QLatin1String("write") || stage == QLatin1String("rebooting"))
        onInstall(install);
    updateActions();
}

void RemoteInstallDialog::adoptInstaller(const QJsonObject &installer)
{
    // Запуска установки нет, а экран установщика на хосте отвечает: пароль - той установки (его помнит
    // ядро) или пароль программы.
    QString password = str(installer, "password");
    if (password.isEmpty())
        password = m_password->text();
    const QString where = QStringLiteral("%1:%2").arg(str(installer, "address")).arg(installer.value(QStringLiteral("port")).toInt());
    m_vnc = QJsonObject{{QStringLiteral("address"), installer.value(QStringLiteral("address"))},
                        {QStringLiteral("port"), installer.value(QStringLiteral("port"))},
                        {QStringLiteral("password"), password}};
    m_installerFound = true;
    log(QStringLiteral("На хосте открыт экран установщика %1 (установка начата раньше): кнопка «Экран установки»").arg(where));
    setPage(JobPage);
    updateActions();
}

qint64 RemoteInstallDialog::liveSize() const
{
    const QJsonObject place = target();
    return str(place, "kind") == QLatin1String("written") ? num(place, "live_size") : num(m_iso, "live_size");
}

void RemoteInstallDialog::savePassword()
{
    // Пароль сборки не записывается: сборка с другим паролем меняет его, пока его не изменили в окне.
    if (!m_settings || !passwordPattern().match(m_password->text()).hasMatch())
        return;
    if (m_password->text() == defaultPassword())
        m_settings->remove(QStringLiteral("password"));
    else
        m_settings->setValue(QStringLiteral("password"), m_password->text());
}

void RemoteInstallDialog::browseIso()
{
    const QString current = m_isoPath->text().trimmed();
    const QString dir = !current.isEmpty() ? QFileInfo(current).absolutePath()
                                           : m_settings->value(QStringLiteral("dir"), QDir::homePath()).toString();
    const QString file = QFileDialog::getOpenFileName(this, QStringLiteral("Образ ISO"), dir,
                                                      QStringLiteral("Образы ISO (*.iso);;Все файлы (*)"));
    if (file.isEmpty())
        return;
    m_settings->setValue(QStringLiteral("dir"), QFileInfo(file).absolutePath());
    m_isoPath->setText(QDir::toNativeSeparators(file));
    openIso(m_isoPath->text());
}

void RemoteInstallDialog::openIso(const QString &path)
{
    m_iso = {};
    m_isoError.clear();
    m_targetsData = {};
    m_targetKey.clear();
    rebuildTargets();
    if (path.isEmpty()) {
        m_isoInfo->clear();
        m_settings->remove(QStringLiteral("iso"));
        loadTargets();
        updateActions();
        return;
    }
    const int request = ++m_isoRequest;
    m_isoInfo->setText(QStringLiteral("Чтение образа…"));
    updateActions();
    m_connection->request("POST", QStringLiteral("/install/iso"), QJsonObject{{QStringLiteral("path"), path}}, {}, this,
                          [this, request, path](const ApiResult &result) {
                              if (request != m_isoRequest)
                                  return;
                              if (!result.ok) {
                                  m_isoError = result.message;
                                  m_isoInfo->setText(QStringLiteral("Образ не прочитан: %1").arg(result.message));
                                  updateActions();
                                  return;
                              }
                              m_settings->setValue(QStringLiteral("iso"), path);
                              applyIso(result.data.toObject());
                              loadTargets();
                          });
}

void RemoteInstallDialog::applyIso(const QJsonObject &iso)
{
    m_iso = iso;
    m_isoError = str(iso, "error");
    if (m_isoPath->text().trimmed().isEmpty())
        m_isoPath->setText(str(iso, "path"));
    const QJsonObject installer = iso.value(QStringLiteral("installer")).toObject();
    QStringList lines;
    lines << QStringLiteral("%1, %2, метка «%3»").arg(str(iso, "name"), sizeText(num(iso, "size")), str(iso, "label"));
    if (!installer.isEmpty())
        lines << QStringLiteral("Пункт установки: %1 (ядро %2, %3)")
                     .arg(str(installer, "title"), str(installer, "kernel"),
                          sizeText(num(installer, "kernel_size") + num(installer, "initrd_size")));
    if (!m_isoError.isEmpty())
        lines << m_isoError;
    m_isoInfo->setText(lines.join(QLatin1Char('\n')));
    updateActions();
}

void RemoteInstallDialog::applySupport(const QJsonObject &support)
{
    m_support = support;
    QStringList lines;
    if (!support.value(QStringLiteral("ok")).toBool()) {
        lines << QStringLiteral("Установку на этом хосте не запустить: %1").arg(str(support, "reason"));
    } else {
        const QJsonObject network = support.value(QStringLiteral("network")).toObject();
        lines << QStringLiteral("Установщик выйдет в сеть через %1 с адресом %2, экран установки - %2:5901")
                     .arg(str(network, "dev"), str(network, "address"));
    }
    for (const QJsonValue &warning : support.value(QStringLiteral("warnings")).toArray())
        lines << warning.toString();
    for (const QJsonValue &value : support.value(QStringLiteral("images")).toArray()) {
        const QJsonObject image = value.toObject();
        if (str(image, "error").isEmpty())
            lines << QStringLiteral("В разделе %1 уже записан образ %2: установщик можно загрузить с него без файла ISO")
                         .arg(str(image, "device"), str(image, "label").isEmpty() ? QStringLiteral("без метки")
                                                                                  : QStringLiteral("«%1»").arg(str(image, "label")));
    }
    m_hint->setText(lines.join(QLatin1Char('\n')));
    updateActions();
}

void RemoteInstallDialog::loadTargets()
{
    // Без файла образа ядро даёт только разделы хоста с образом, записанным раньше (загрузка с раздела).
    if (m_iid.isEmpty() || m_fingerprint.isEmpty() || !m_connection)
        return;
    const int request = ++m_targetsRequest;
    const QString iid = m_iid;
    m_connection->request("POST", QStringLiteral("/install/targets"),
                          QJsonObject{{QStringLiteral("iid"), iid}, {QStringLiteral("size"), double(num(m_iso, "size"))},
                                      {QStringLiteral("uuid"), str(m_iso, "uuid")}},
                          {}, this, [this, request, iid](const ApiResult &result) {
                              if (request != m_targetsRequest || iid != m_iid)
                                  return;
                              if (!result.ok) {
                                  m_status->setText(QStringLiteral("Места для образа не получены: %1").arg(result.message));
                                  return;
                              }
                              applyTargets(result.data.toObject());
                          });
}

void RemoteInstallDialog::applyTargets(const QJsonObject &targets)
{
    m_targetsData = targets;
    m_fingerprint = str(targets, "fingerprint");
    // Выбор сохраняется, пока место доступно; иначе - первое свободное место, затем первый раздел.
    QString keep;
    QString firstFree;
    QString endOfDisk;
    QString anyShrink;
    for (const QJsonValue &value : targets.value(QStringLiteral("items")).toArray()) {
        const QJsonObject item = value.toObject();
        if (!str(item, "reason").isEmpty())
            continue;
        const QString kind = str(item, "kind");
        if (str(item, "key") == m_targetKey)
            keep = m_targetKey;
        if (kind == QLatin1String("free") && !item.value(QStringLiteral("end")).toBool() && firstFree.isEmpty())
            firstFree = str(item, "key");
        if (kind == QLatin1String("shrink")) {
            if (item.value(QStringLiteral("last")).toBool() && endOfDisk.isEmpty())
                endOfDisk = str(item, "key");
            if (anyShrink.isEmpty())
                anyShrink = str(item, "key");
        }
    }
    // Без свободного места - место в конце диска (последний раздел уменьшается на размер образа);
    // раздел с данными сам не выбирается: его перезапись выбирает человек.
    // Файла образа нет: остаётся загрузка с раздела, где образ уже записан.
    QString written;
    for (const QJsonValue &value : targets.value(QStringLiteral("items")).toArray()) {
        const QJsonObject item = value.toObject();
        if (str(item, "kind") == QLatin1String("written") && str(item, "reason").isEmpty()) {
            written = str(item, "key");
            break;
        }
    }
    if (m_iso.isEmpty() && !written.isEmpty())
        m_targetKey = !keep.isEmpty() ? keep : written;
    else
        m_targetKey = !keep.isEmpty() ? keep : !firstFree.isEmpty() ? firstFree : !endOfDisk.isEmpty() ? endOfDisk : anyShrink;
    rebuildTargets();
}

void RemoteInstallDialog::selectTarget(const QString &key)
{
    // Щелчок по разделу полосы: уже записанный в него образ, затем перезапись, а если она недоступна - место
    // в конце раздела.
    for (const QString &candidate : {QStringLiteral("written:") + key, key, QStringLiteral("shrink:") + key}) {
        for (const QJsonValue &value : m_targetsData.value(QStringLiteral("items")).toArray()) {
            const QJsonObject item = value.toObject();
            if (str(item, "key") == candidate && str(item, "reason").isEmpty()) {
                m_targetKey = candidate;
                rebuildTargets();
                return;
            }
        }
    }
}

QJsonObject RemoteInstallDialog::target() const
{
    for (const QJsonValue &value : m_targetsData.value(QStringLiteral("items")).toArray())
        if (str(value.toObject(), "key") == m_targetKey)
            return value.toObject();
    return {};
}

void RemoteInstallDialog::rebuildTargets()
{
    m_syncing = true;
    m_targets->clear();
    const QJsonArray items = m_targetsData.value(QStringLiteral("items")).toArray();
    QHash<QString, QJsonObject> byKey;
    const QColor muted = HintLabel::hintColor(palette());
    QTreeWidgetItem *current = nullptr;
    for (const QJsonValue &value : items) {
        const QJsonObject item = value.toObject();
        byKey.insert(str(item, "key"), item);
        auto *line = new QTreeWidgetItem(m_targets);
        line->setText(PlaceColumn, str(item, "text"));
        line->setText(SizeColumn, sizeText(num(item, "size")));
        const QString reason = str(item, "reason");
        line->setText(NoteColumn, reason.isEmpty() ? str(item, "warning") : reason);
        line->setToolTip(NoteColumn, line->text(NoteColumn));
        line->setData(PlaceColumn, KeyRole, str(item, "key"));
        const QString kind = str(item, "kind");
        line->setIcon(PlaceColumn, icons::icon(kind == QLatin1String("partition") || kind == QLatin1String("written")
                                                   ? QStringLiteral("info_storage") : QStringLiteral("menu_new_file")));
        if (!reason.isEmpty()) {
            line->setDisabled(true);
            for (int column = 0; column < ColumnCount; ++column)
                line->setForeground(column, muted);
        }
        if (str(item, "key") == m_targetKey)
            current = line;
    }
    m_targets->setCurrentItem(current);

    QList<PartitionDisk> disks;
    for (const QJsonValue &value : m_targetsData.value(QStringLiteral("disks")).toArray()) {
        const QJsonObject disk = value.toObject();
        PartitionDisk bar;
        bar.size = num(disk, "size");
        bar.title = QStringLiteral("%1  %2  %3").arg(str(disk, "path"), str(disk, "model"), sizeText(bar.size)).simplified();
        for (const QJsonValue &part : disk.value(QStringLiteral("partitions")).toArray()) {
            const QJsonObject item = part.toObject();
            if (item.value(QStringLiteral("extended")).toBool())
                continue;
            PartitionSegment segment;
            segment.key = str(item, "key");
            segment.start = num(item, "start");
            segment.size = num(item, "size");
            segment.fstype = str(item, "fstype");
            segment.used = item.contains(QStringLiteral("used")) ? num(item, "used") : -1;
            segment.text = QStringLiteral("%1 %2").arg(QFileInfo(str(item, "path")).fileName(), sizeText(segment.size));
            const QJsonObject choice = byKey.value(segment.key);
            segment.unavailable = choice.isEmpty() || !str(choice, "reason").isEmpty();
            segment.toolTip = str(choice, "text") + QLatin1Char('\n') + (segment.unavailable ? str(choice, "reason")
                                                                                              : str(choice, "warning"));
            segment.selected = segment.key == m_targetKey;
            segment.replaced = segment.selected;
            // Раздел, куда образ уже записан: его можно выбрать, даже если перезаписать нельзя.
            const QJsonObject written = byKey.value(QStringLiteral("written:") + segment.key);
            if (!written.isEmpty() && str(written, "reason").isEmpty()) {
                segment.unavailable = false;
                segment.toolTip = str(written, "text") + QLatin1Char('\n') + str(written, "warning");
                segment.selected = segment.selected || QStringLiteral("written:") + segment.key == m_targetKey;
            }
            const QJsonObject shrink = byKey.value(QStringLiteral("shrink:") + segment.key);
            if (!shrink.isEmpty() && QStringLiteral("shrink:") + segment.key == m_targetKey) {
                // Уменьшаемый раздел и новый раздел образа в его конце.
                segment.selected = true;
                segment.size = num(shrink, "new_size");
                segment.text = QStringLiteral("%1 %2").arg(QFileInfo(str(item, "path")).fileName(), sizeText(segment.size));
                bar.segments.append(segment);
                PartitionSegment created;
                created.kind = PartitionSegment::Created;
                created.start = num(shrink, "start");
                created.size = num(shrink, "size");
                created.text = QStringLiteral("ISO %1").arg(sizeText(created.size));
                created.fstype = QStringLiteral("iso9660");
                created.toolTip = str(shrink, "warning");
                bar.segments.append(created);
                continue;
            }
            bar.segments.append(segment);
        }
        for (const QJsonValue &free : disk.value(QStringLiteral("free")).toArray()) {
            const QJsonObject item = free.toObject();
            PartitionSegment segment;
            segment.key = str(item, "key");
            segment.kind = PartitionSegment::Free;
            segment.start = num(item, "start");
            segment.size = num(item, "size");
            segment.text = sizeText(segment.size);
            const QJsonObject choice = byKey.value(segment.key);
            segment.unavailable = choice.isEmpty() || !str(choice, "reason").isEmpty();
            segment.toolTip = QStringLiteral("Свободно %1").arg(sizeText(segment.size))
                              + (segment.unavailable ? QLatin1Char('\n') + str(choice, "reason") : QString());
            // Конец того же свободного места - отдельное место списка (free_end:).
            const QString endKey = QStringLiteral("free_end:") + segment.key.mid(int(qstrlen("free:")));
            const bool atEnd = m_targetKey == endKey;
            segment.selected = segment.key == m_targetKey || atEnd;
            if (segment.selected) {
                // Новый раздел под образ - в начале или в конце свободного места, остаток остаётся свободным.
                const qint64 need = std::min(num(m_targetsData, "need"), segment.size);
                PartitionSegment created = segment;
                created.kind = PartitionSegment::Created;
                created.size = need;
                if (atEnd)
                    created.start = segment.start + segment.size - need;
                created.text = QStringLiteral("ISO %1").arg(sizeText(need));
                created.fstype = QStringLiteral("iso9660");
                bar.segments.append(created);
                if (segment.size - need >= 1024 * 1024) {
                    segment.selected = false;
                    if (!atEnd)
                        segment.start += need;
                    segment.size -= need;
                    segment.text = sizeText(segment.size);
                    segment.key.clear();
                    bar.segments.append(segment);
                }
                continue;
            }
            bar.segments.append(segment);
        }
        std::sort(bar.segments.begin(), bar.segments.end(),
                  [](const PartitionSegment &a, const PartitionSegment &b) { return a.start < b.start; });
        disks.append(bar);
    }
    m_bars->setDisks(disks);
    m_syncing = false;
    updateActions();
}

QString RemoteInstallDialog::startReason() const
{
    if (m_iid.isEmpty())
        return QStringLiteral("Отметьте хост в дереве");
    const bool fromPartition = str(target(), "kind") == QLatin1String("written");
    if (!fromPartition) {
        if (m_iso.isEmpty())
            return m_isoError.isEmpty() ? QStringLiteral("Выберите образ ISO или раздел хоста с образом") : m_isoError;
        if (!m_isoError.isEmpty())
            return m_isoError;
    }
    if (m_support.isEmpty())
        return QStringLiteral("Хост ещё не проверен");
    if (!m_support.value(QStringLiteral("ok")).toBool())
        return str(m_support, "reason");
    if (m_targetKey.isEmpty() || target().isEmpty())
        return QStringLiteral("Выберите место для образа");
    if (!passwordPattern().match(m_password->text()).hasMatch())
        return QStringLiteral("Пароль VNC - от 6 до 8 латинских букв и цифр");
    if (m_ram->isChecked()) {
        const qint64 need = liveSize() + 2LL * 1024 * 1024 * 1024;
        const qint64 memory = num(m_support, "memory");
        if (liveSize() <= 0)
            return QStringLiteral("Образ в память - только у живого образа");
        if (memory > 0 && memory < need)
            return QStringLiteral("Памяти хоста (%1) мало для образа в памяти: нужно %2").arg(sizeText(memory), sizeText(need));
    }
    return {};
}

QJsonObject RemoteInstallDialog::requestBody() const
{
    if (!startReason().isEmpty())
        return {};
    return QJsonObject{{QStringLiteral("action"), QStringLiteral("install")},
                       {QStringLiteral("iid"), m_iid},
                       {QStringLiteral("iso"), str(m_iso, "path")},
                       {QStringLiteral("target"), QJsonObject{{QStringLiteral("key"), m_targetKey}}},
                       {QStringLiteral("ram"), m_ram->isChecked()},
                       {QStringLiteral("password"), m_password->text()},
                       {QStringLiteral("lang"), m_lang->currentData().toString()},
                       {QStringLiteral("reboot"), m_reboot->isChecked()},
                       {QStringLiteral("fingerprint"), m_fingerprint},
                       {QStringLiteral("confirm"), true}};
}

void RemoteInstallDialog::updateActions()
{
    const bool running = isRunning();
    const bool installing = running && m_runAction == QLatin1String("install");
    const QString reason = startReason();
    emit navigationChanged();
    m_start->setText(installing ? QStringLiteral("Прервать") : QStringLiteral("Начать установку"));
    const QString startIcon = installing ? QStringLiteral("menu_abort") : QStringLiteral("ve_play");
    if (m_start->property("dnoIconKey").toString() != startIcon) {
        m_start->setIcon(icons::icon(startIcon));
        m_start->setProperty("dnoIconKey", startIcon);
    }
    m_start->setEnabled(installing || (!running && reason.isEmpty()));
    m_start->setToolTip(installing ? QStringLiteral("Прервать запись образа или ожидание установщика") : reason);
    // Причина видна, когда хост выбран и проверен (до этого её показывает строка состояния).
    const bool showReason = !running && !reason.isEmpty() && !m_iid.isEmpty() && !m_support.isEmpty();
    m_startReason->setText(showReason ? reason : QString());
    m_startReason->setToolTip(showReason ? reason : QString());
    m_viewer->setEnabled(!str(m_vnc, "address").isEmpty());
    m_cleanup->setEnabled(!running && !m_iid.isEmpty() && m_support.value(QStringLiteral("ok")).toBool());
    m_hosts->setEnabled(!installing);
    m_targets->setEnabled(!running);
    m_password->setEnabled(!running);
    m_lang->setEnabled(!running);
    m_reboot->setEnabled(!running);
    const bool live = liveSize() > 0;
    m_ram->setEnabled(!running && live);
    // Без выбранного места отметку не снимать: она понадобится, когда место появится.
    if (!live && m_ram->isChecked() && !target().isEmpty())
        m_ram->setChecked(false);
    m_isoPath->setEnabled(!running);
}

void RemoteInstallDialog::askStart()
{
    const QJsonObject body = requestBody();
    if (body.isEmpty())
        return;
    const QJsonObject place = target();
    QStringList lines;
    if (str(place, "kind") == QLatin1String("free"))
        lines << QStringLiteral("- в %1 свободного места %2 будет создан раздел %3 для образа")
                     .arg(place.value(QStringLiteral("end")).toBool() ? QStringLiteral("конце") : QStringLiteral("начале"),
                          str(place, "disk"),
                          sizeText(num(m_targetsData, "need")));
    else if (str(place, "kind") == QLatin1String("shrink")) {
        lines << QStringLiteral("- раздел %1 уменьшится до %2 (данные останутся), в его конце будет создан раздел %3 "
                                "для образа")
                     .arg(str(place, "device"), sizeText(num(place, "new_size")), sizeText(num(place, "size")));
        if (place.value(QStringLiteral("offline")).toBool())
            lines << QStringLiteral("- на время уменьшения %1 отключится: сеансы пользователей на хосте завершатся")
                         .arg(place.value(QStringLiteral("points")).toVariant().toStringList().join(QStringLiteral(", ")));
    }
    else if (str(place, "kind") == QLatin1String("written"))
        lines << QStringLiteral("- установщик загрузится с раздела %1 (образ %2): образ не записывается заново, раздел "
                                "не меняется")
                     .arg(str(place, "device"), str(place, "label").isEmpty() ? QStringLiteral("без метки")
                                                                              : QStringLiteral("«%1»").arg(str(place, "label")));
    else
        lines << QStringLiteral("- раздел %1 будет перезаписан образом: ВСЕ ДАННЫЕ РАЗДЕЛА ПРОПАДУТ").arg(str(place, "device"));
    if (str(place, "kind") != QLatin1String("written"))
        lines << QStringLiteral("- образ %1 (%2) будет записан туда по сети").arg(str(m_iso, "name"), sizeText(num(m_iso, "size")));
    lines << QStringLiteral("- в загрузку хоста добавится одноразовый пункт установщика");
    lines << (m_reboot->isChecked() ? QStringLiteral("- хост сразу перезагрузится в установщик")
                                    : QStringLiteral("- установщик загрузится при следующей перезагрузке хоста"));
    const QString disk = str(place, "disk");
    const QString media = m_ram->isChecked()
        ? QStringLiteral("Образ загрузится в память: диск %1 будет доступен в установщике, кроме самого раздела образа "
                         "(его можно удалить после установки).").arg(disk)
        : QStringLiteral("Диск %1 с образом установщик для установки не предложит (на нём источник установки): чтобы "
                         "ставить систему на этот диск, отметьте «Образ в память» или выберите место на другом диске.")
              .arg(disk);
    QString text = QStringLiteral("Установка системы на хост %1:\n\n%2\n\nРазметку дисков и установку вы выбираете "
                                  "в самом установщике: он может стереть систему хоста. %3 Продолжить?")
                       .arg(hostName(), lines.join(QLatin1Char('\n')), media);
    QMessageBox box(QMessageBox::Warning, windowTitle(), text, QMessageBox::Yes | QMessageBox::No, this);
    box.setDefaultButton(QMessageBox::No);
    box.button(QMessageBox::Yes)->setText(QStringLiteral("Начать"));
    if (box.exec() == QMessageBox::Yes)
        startInstall();
}

void RemoteInstallDialog::setRunning(const QString &runId, const QString &action)
{
    const bool was = isRunning();
    m_runId = runId;
    m_runAction = action;
    m_progress->setVisible(!runId.isEmpty());
    m_progress->setRange(0, 0);
    m_progress->setTextVisible(false);
    updateActions();
    // Установка идёт: показать страницу «Выполнение».
    if (action == QLatin1String("install") && !runId.isEmpty())
        setPage(JobPage);
    if (was != isRunning())
        emit runningChanged(isRunning());
}

bool RemoteInstallDialog::startInspect()
{
    if (isRunning() || m_iid.isEmpty())
        return false;
    const QString runId = QUuid::createUuid().toString(QUuid::Id128);
    setRunning(runId, QStringLiteral("install_inspect"));
    m_status->setText(QStringLiteral("Проверка хоста…"));
    m_connection->request("POST", QStringLiteral("/partitions/runs"),
                          QJsonObject{{QStringLiteral("run_id"), runId}, {QStringLiteral("action"), QStringLiteral("install_inspect")},
                                      {QStringLiteral("iid"), m_iid}},
                          {}, this, [this, runId](const ApiResult &result) {
                              if (result.ok || runId != m_runId)
                                  return;
                              setRunning({}, {});
                              m_status->setText(QStringLiteral("Проверка не запущена: %1").arg(result.message));
                          });
    return true;
}

bool RemoteInstallDialog::startInstall()
{
    QJsonObject body = requestBody();
    if (isRunning() || body.isEmpty())
        return false;
    const QString runId = QUuid::createUuid().toString(QUuid::Id128);
    body.insert(QStringLiteral("run_id"), runId);
    m_vnc = {};
    setRunning(runId, QStringLiteral("install"));
    m_status->setText(QStringLiteral("Установка…"));
    const QJsonObject place = target();
    log(QStringLiteral("Начата установка с %1 на %2")
            .arg(str(place, "kind") == QLatin1String("written") ? QStringLiteral("раздела %1").arg(str(place, "device"))
                                                                : str(m_iso, "name"),
                 hostName()));
    m_settings->setValue(QStringLiteral("lang"), m_lang->currentData());
    m_settings->setValue(QStringLiteral("reboot"), m_reboot->isChecked());
    m_settings->setValue(QStringLiteral("ram"), m_ram->isChecked());
    m_connection->request("POST", QStringLiteral("/partitions/runs"), body, {}, this, [this, runId](const ApiResult &result) {
        if (result.ok || runId != m_runId)
            return;
        setRunning({}, {});
        m_status->setText(QStringLiteral("Установка не запущена: %1").arg(result.message));
        log(m_status->text());
        // Разметка хоста изменилась после проверки: места читаются заново.
        if (result.status == 409)
            startInspect();
    });
    return true;
}

bool RemoteInstallDialog::startCleanup()
{
    if (isRunning() || m_iid.isEmpty())
        return false;
    const QString runId = QUuid::createUuid().toString(QUuid::Id128);
    setRunning(runId, QStringLiteral("install_cleanup"));
    m_status->setText(QStringLiteral("Уборка пункта установщика…"));
    m_connection->request("POST", QStringLiteral("/partitions/runs"),
                          QJsonObject{{QStringLiteral("run_id"), runId}, {QStringLiteral("action"), QStringLiteral("install_cleanup")},
                                      {QStringLiteral("iid"), m_iid}},
                          {}, this, [this, runId](const ApiResult &result) {
                              if (result.ok || runId != m_runId)
                                  return;
                              setRunning({}, {});
                              m_status->setText(QStringLiteral("Уборка не запущена: %1").arg(result.message));
                          });
    return true;
}

void RemoteInstallDialog::openViewer()
{
    const QString address = str(m_vnc, "address");
    if (address.isEmpty() || !m_connection)
        return;
    openInstallerViewer(m_connection, m_iid, hostName(), address, quint16(m_vnc.value(QStringLiteral("port")).toInt()),
                        str(m_vnc, "password"));
}

void RemoteInstallDialog::log(const QString &line)
{
    m_journal->appendPlainText(QStringLiteral("%1  %2").arg(QTime::currentTime().toString(QStringLiteral("HH:mm:ss")), line));
}

void RemoteInstallDialog::handleEvent(const QString &type, const QJsonObject &data)
{
    if (m_runId.isEmpty() || (m_connection && str(data, "client_id") != m_connection->clientId())
        || str(data, "run_id") != m_runId)
        return;
    if (type == QLatin1String("partitions.state")) {
        const QString phase = str(data, "phase");
        if (!phase.isEmpty() && str(data, "state") != QLatin1String("failed")) {
            if (m_runAction == QLatin1String("install") && phase + QStringLiteral("…") != m_status->text())
                log(phase);
            m_status->setText(phase + QStringLiteral("…"));
        }
    } else if (type == QLatin1String("partitions.step")) {
        if (str(data, "state") == QLatin1String("running"))
            log(str(data, "text"));
    } else if (type == QLatin1String("partitions.inspect")) {
        m_fingerprint = str(data, "fingerprint");
    } else if (type == QLatin1String("partitions.install_support")) {
        applySupport(data.value(QStringLiteral("support")).toObject());
    } else if (type == QLatin1String("partitions.install")) {
        onInstall(data);
    } else if (type == QLatin1String("partitions.finished")) {
        onFinished(data);
    }
}

void RemoteInstallDialog::onInstall(const QJsonObject &data)
{
    const QString stage = str(data, "stage");
    if (stage == QLatin1String("write")) {
        const qint64 total = std::max<qint64>(1, num(data, "total"));
        const qint64 done = num(data, "done");
        m_progress->setRange(0, 1000);
        m_progress->setValue(int(done * 1000 / total));
        m_progress->setTextVisible(true);
        m_progress->setFormat(QStringLiteral("%1 из %2").arg(sizeText(done), sizeText(total)));
        m_status->setText(QStringLiteral("Запись образа: %1%").arg(done * 100 / total));
        return;
    }
    m_vnc = QJsonObject{{QStringLiteral("address"), data.value(QStringLiteral("address"))},
                        {QStringLiteral("port"), data.value(QStringLiteral("port"))},
                        {QStringLiteral("password"), data.value(QStringLiteral("password"))}};
    m_progress->setRange(0, 0);
    m_progress->setTextVisible(false);
    if (stage == QLatin1String("rebooting")) {
        log(QStringLiteral("Хост перезагружается в установщик, ожидание экрана %1:%2")
                .arg(str(m_vnc, "address")).arg(m_vnc.value(QStringLiteral("port")).toInt()));
    } else if (stage == QLatin1String("vnc")) {
        log(QStringLiteral("Экран установки открыт"));
        openViewer();
    }
    updateActions();
}

void RemoteInstallDialog::onFinished(const QJsonObject &data)
{
    const QString action = m_runAction;
    const bool ok = data.value(QStringLiteral("ok")).toBool();
    const QString error = str(data, "error");
    setRunning({}, {});
    const QStringList notes = data.value(QStringLiteral("notes")).toVariant().toStringList();
    if (action == QLatin1String("install_inspect")) {
        // Хост в установщике (SSH там нет): проверка не проходит, а экран установки доступен.
        const bool inInstaller = !ok && !str(m_vnc, "address").isEmpty();
        if (ok && m_installerFound) {
            // Хост отвечает из своей системы: найденный экран VNC - не установщик.
            m_installerFound = false;
            m_vnc = {};
        }
        m_status->setText(ok ? QStringLiteral("Хост проверен")
                          : inInstaller ? QStringLiteral("Хост в установщике: ведите установку в окне экрана")
                                        : QStringLiteral("Проверка не удалась: %1").arg(error));
        if (ok)
            loadTargets();
        updateActions();
        return;
    }
    for (const QString &note : notes)
        log(note);
    if (action == QLatin1String("install_cleanup")) {
        m_status->setText(ok ? notes.join(QStringLiteral(". ")) : QStringLiteral("Уборка не удалась: %1").arg(error));
        return;
    }
    if (ok) {
        const QJsonObject vnc = data.value(QStringLiteral("vnc")).toObject();
        if (!vnc.isEmpty())
            m_vnc = vnc;
        m_status->setText(m_reboot->isChecked() ? QStringLiteral("Установщик запущен: ведите установку в окне экрана")
                                                : QStringLiteral("Пункт загрузки готов: установщик запустится после перезагрузки"));
        updateActions();
        return;
    }
    m_status->setText(QStringLiteral("Установка не удалась: %1").arg(error));
    log(m_status->text());
    // Хост уже перезагружен в установщик (экран не ответил вовремя): проверять систему нечего.
    if (!str(m_vnc, "address").isEmpty()) {
        updateActions();
        return;
    }
    // Разметка могла измениться (новый раздел): места для образа читаются заново.
    QTimer::singleShot(0, this, [this] { startInspect(); });
}

bool RemoteInstallDialog::confirmClose()
{
    if (qApp->property("dnoQuitting").toBool())
        return true;
    if (isRunning() && m_runAction == QLatin1String("install"))
        return QMessageBox::question(this, windowTitle(),
                                     QStringLiteral("Установка идёт на хосте и дойдёт до конца без окна. Закрыть окно?"),
                                     QMessageBox::Yes | QMessageBox::No, QMessageBox::No) == QMessageBox::Yes;
    return true;
}

void RemoteInstallDialog::saveState()
{
    m_settings->setValue(QStringLiteral("splitter"), m_split->saveState());
}

void RemoteInstallDialog::reject()
{
    if (!confirmClose())
        return;
    if (isRunning() && m_runAction == QLatin1String("install_inspect"))
        m_connection->request("POST", QStringLiteral("/partitions/runs/%1/cancel").arg(m_runId), QJsonObject(), {},
                              m_connection, [](const ApiResult &) {});
    saveState();
    QDialog::reject();
}

void RemoteInstallDialog::closeEvent(QCloseEvent *event)
{
    if (!confirmClose()) {
        event->ignore();
        return;
    }
    if (isRunning() && m_runAction == QLatin1String("install_inspect"))
        m_connection->request("POST", QStringLiteral("/partitions/runs/%1/cancel").arg(m_runId), QJsonObject(), {},
                              m_connection, [](const ApiResult &) {});
    saveState();
    event->accept();
}

} // namespace dno
