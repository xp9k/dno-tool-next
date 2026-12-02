#include "ui/settings/veyonsettings.h"

#include "core/coreconnection.h"
#include "ui/common/hintlabel.h"
#include "ui/common/icons.h"
#include "ui/common/pending.h"
#include "ui/settings/thumbnailsettings.h"

#include <QAbstractItemView>
#include <QBuffer>
#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHash>
#include <QHeaderView>
#include <QInputDialog>
#include <QJsonArray>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPixmap>
#include <QPlainTextEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QRegularExpression>
#include <QScrollArea>
#include <QSlider>
#include <QSpinBox>
#include <QTabWidget>
#include <QTableWidget>
#include <QTimer>
#include <QVBoxLayout>

#include <cmath>

namespace dno {

namespace {

constexpr int LoadTimeoutMs = 120000;  // несколько вызовов veyon-cli
constexpr int AdminTimeoutMs = 300000; // запрос авторизации ждёт пользователя

QLabel *rightLabel(const QString &text)
{
    auto *label = new QLabel(text);
    label->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    return label;
}

// PNG data-URI значка темы для rich text: файлов значков на диске нет.
QString iconDataUri(const QString &key, int size = 14)
{
    const QPixmap pixmap = icons::icon(key).pixmap(size, size);
    if (pixmap.isNull())
        return {};
    QByteArray png;
    QBuffer buffer(&png);
    buffer.open(QIODevice::WriteOnly);
    pixmap.toImage().save(&buffer, "PNG");
    return QStringLiteral("data:image/png;base64,") + QString::fromLatin1(png.toBase64());
}

QString imgTag(const QString &uri)
{
    return uri.isEmpty() ? QString() : QStringLiteral("<img src=\"%1\" width=\"14\" height=\"14\">").arg(uri);
}

} // namespace

// --- Виджет --------------------------------------------------------------------------------

VeyonConfigWidget::VeyonConfigWidget(CoreConnection *connection, QWidget *parent)
    : QWidget(parent), m_connection(connection)
{
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(8);
    m_tabs = new QTabWidget;
    m_connectionTab = buildConnectionTab();
    m_tabs->addTab(m_connectionTab, QStringLiteral("Подключение"));
    m_tabs->addTab(buildKeysTab(), QStringLiteral("Ключи"));
    m_tabs->addTab(buildDiagnosticsTab(), QStringLiteral("Диагностика"));
    m_tabs->addTab(buildInstallTab(), QStringLiteral("Установка"));
    updateTransportView();
    setTabsEnabled(false);
    layout->addWidget(m_tabs);

    auto *bottom = new QHBoxLayout;
    m_loadLabel = new QLabel(QStringLiteral("Загрузка данных Veyon…"));
    bottom->addWidget(m_loadLabel);
    m_loadProgress = new QProgressBar;
    m_loadProgress->setRange(0, 0);
    m_loadProgress->setTextVisible(false);
    m_loadProgress->setFixedHeight(16);
    m_loadProgress->setMaximumWidth(220);
    bottom->addWidget(m_loadProgress);
    bottom->addStretch();
    layout->addLayout(bottom);

    connect(m_webapiEnabled, &QCheckBox::toggled, this, [this](bool enabled) {
        // Повторное переключение - после ответа (запрос авторизации).
        m_webapiEnabled->setEnabled(false);
        runAdmin({{QStringLiteral("op"), QStringLiteral("webapi_enabled")}, {QStringLiteral("enabled"), enabled}},
                 [this](bool ok, const QString &error, bool permission) {
                     m_webapiEnabled->setEnabled(true);
                     if (!ok) {
                         showOperationError(QStringLiteral("включение/отключение WebAPI"), error, permission);
                         startLoader(false);  // вернуть фактическое состояние
                         return;
                     }
                     askRestart(QStringLiteral("Для применения изменений WebAPI требуется перезапустить Veyon Service. "
                                               "Перезапустить сейчас?"));
                 });
    });

    // Настройки программы мгновенно, затем данные veyon-cli в фоне.
    m_connection->get(QStringLiteral("/veyon/settings"), this, [this](const ApiResult &result) {
        if (result.ok) {
            m_settings = result.object();
            m_webapiUrl->setText(m_settings.value(QStringLiteral("webapi_url")).toString());
        }
        startLoader(true);
    });
}

QPushButton *VeyonConfigWidget::button(const QString &name) const
{
    for (QPushButton *candidate : findChildren<QPushButton *>()) {
        if (candidate->text() == name)
            return candidate;
    }
    return nullptr;
}

void VeyonConfigWidget::showWebApiSection()
{
    m_tabs->setCurrentWidget(m_connectionTab);
    if (m_webapiGroup->isVisibleTo(this))
        m_connLimitSlider->setFocus();
}

bool VeyonConfigWidget::transportUsesWebApi() const
{
    return m_transportCombo->currentData().toString() != QLatin1String("native");
}

void VeyonConfigWidget::updateTransportView()
{
    // Напрямую ядро говорит с Veyon Server хостов само: WebAPI и локальная служба Veyon
    // нужны только способам webapi и cli (миниатюры у обоих идут через WebAPI).
    const bool webapi = transportUsesWebApi();
    m_webapiGroup->setVisible(webapi);
    m_serviceGroup->setVisible(webapi);
    m_transportHint->setVisible(!webapi);
}

void VeyonConfigWidget::setTabsEnabled(bool enabled)
{
    m_tabs->setEnabled(enabled);
}

int VeyonConfigWidget::connLimitFromSlider(int value)
{
    return 1 << value;
}

int VeyonConfigWidget::sliderFromConnLimit(int limit)
{
    if (limit <= 0)
        return 5;
    return qBound(5, int(std::log2(double(limit))), 10);
}

// --- Вкладка «Подключение» ---------------------------------------------------------------

QWidget *VeyonConfigWidget::buildConnectionTab()
{
    auto *tab = new QWidget;
    auto *tabLayout = new QVBoxLayout(tab);
    tabLayout->setSpacing(10);

    // Способ связи с Veyon Server хостов: напрямую, через WebAPI или veyon-cli.
    auto *featureGroup = new QGroupBox(QStringLiteral("Связь с хостами"));
    auto *featureGrid = new QGridLayout(featureGroup);
    QLabel *transportLabel = rightLabel(QStringLiteral("&Способ:"));
    featureGrid->addWidget(transportLabel, 0, 0);
    m_transportCombo = new QComboBox;
    m_transportCombo->addItem(QStringLiteral("Напрямую (Veyon Server хоста)"), QStringLiteral("native"));
    m_transportCombo->addItem(QStringLiteral("Через WebAPI локальной службы Veyon"), QStringLiteral("webapi"));
    m_transportCombo->addItem(QStringLiteral("Через командную строку Veyon"), QStringLiteral("cli"));
    m_transportCombo->setToolTip(QStringLiteral(
        "Как программа связывается с Veyon Server хостов.\n\n"
        "Напрямую: миниатюры, функции и окна просмотра и управления идут без локальной службы Veyon, "
        "нужен только закрытый ключ. Окна открываются в окне VNC программы.\n\n"
        "Через WebAPI: миниатюры и функции через WebAPI локальной службы Veyon, "
        "окна - программой Veyon. Функции без открытого соединения идут через командную строку.\n\n"
        "Через командную строку: для каждой функции запускается veyon-cli, миниатюры - через WebAPI."));
    transportLabel->setBuddy(m_transportCombo);
    featureGrid->addWidget(m_transportCombo, 0, 1);
    connect(m_transportCombo, &QComboBox::currentIndexChanged, this, [this] {
        updateTransportView();
        // Сохраняется сразу, как в остальных настройках этой вкладки; в мастере - в черновик.
        if (m_draft) {
            m_settings.insert(QStringLiteral("transport"), m_transportCombo->currentData().toString());
            return;
        }
        m_connection->request(QByteArrayLiteral("PUT"), QStringLiteral("/veyon/settings"),
                              QJsonObject{{QStringLiteral("transport"), m_transportCombo->currentData().toString()}},
                              {}, this, {});
    });
    m_transportHint = new HintLabel(QStringLiteral(
        "Миниатюры, функции и окна идут прямо к Veyon Server хостов: локальная служба Veyon и WebAPI "
        "не нужны, достаточно закрытого ключа (вкладка «Ключи»)."));
    featureGrid->addWidget(m_transportHint, 1, 0, 1, 2);
    featureGrid->setColumnStretch(1, 1);
    tabLayout->addWidget(featureGroup);

    m_webapiGroup = new QGroupBox(QStringLiteral("WebAPI сервер"));
    auto *grid = new QGridLayout(m_webapiGroup);
    m_webapiEnabled = new QCheckBox(QStringLiteral("Включен"));
    m_webapiEnabled->setToolTip(QStringLiteral("Включить/выключить WebAPI сервер Veyon (требует прав администратора)"));
    grid->addWidget(m_webapiEnabled, 0, 0);
    QLabel *portLabel = rightLabel(QStringLiteral("&Порт:"));
    grid->addWidget(portLabel, 0, 1);
    m_portSpin = new QSpinBox;
    m_portSpin->setRange(1, 65535);
    m_portSpin->setValue(11080);
    m_portSpin->setToolTip(QStringLiteral("Порт WebAPI сервера Veyon (по умолчанию 11080)"));
    portLabel->setBuddy(m_portSpin);
    grid->addWidget(m_portSpin, 0, 2);
    m_portButton = new QPushButton(QStringLiteral("Применить"));
    m_portButton->setToolTip(QStringLiteral("Применить новый порт (требует прав администратора и перезапуска сервиса)"));
    connect(m_portButton, &QPushButton::clicked, this, [this] {
        const int port = m_portSpin->value();
        m_portButton->setEnabled(false);
        m_portButton->setText(QStringLiteral("Применение…"));
        runAdmin({{QStringLiteral("op"), QStringLiteral("webapi_port")}, {QStringLiteral("port"), port}},
                 [this, port](bool ok, const QString &error, bool permission) {
                     m_portButton->setEnabled(true);
                     m_portButton->setText(QStringLiteral("Применить"));
                     if (!ok) {
                         showOperationError(QStringLiteral("изменение порта WebAPI"), error, permission);
                         startLoader(false);
                         return;
                     }
                     m_webapiUrl->setText(QStringLiteral("http://localhost:%1/api/v1/").arg(port));
                     askRestart(QStringLiteral("Для применения порта требуется перезапустить Veyon Service. "
                                               "Перезапустить сейчас?"));
                 });
    });
    grid->addWidget(m_portButton, 0, 3);

    // Лимит одновременных соединений WebAPI (WebAPI/ConnectionLimit): степень двойки
    // 32..1024, не меньше числа хостов с Veyon в сети (по соединению на хост).
    QLabel *limitLabel = rightLabel(QStringLiteral("Лимит &соединений:"));
    grid->addWidget(limitLabel, 2, 1);
    auto *limitRow = new QHBoxLayout;
    m_connLimitSlider = new QSlider(Qt::Horizontal);
    m_connLimitSlider->setMinimum(5);
    m_connLimitSlider->setMaximum(10);
    m_connLimitSlider->setSingleStep(1);
    m_connLimitSlider->setPageStep(1);
    m_connLimitSlider->setToolTip(QStringLiteral("Максимальное число одновременных WebAPI-соединений (степень 2).\n"
                                                 "Должно быть >= числа одновременно онлайн хостов с Veyon.\n"
                                                 "По умолчанию 32. Требует прав администратора и перезапуска сервиса."));
    m_connLimitValue = new QLabel(QStringLiteral("32"));
    m_connLimitValue->setMinimumWidth(40);
    m_connLimitValue->setAlignment(Qt::AlignCenter);
    connect(m_connLimitSlider, &QSlider::valueChanged, this,
            [this](int value) { m_connLimitValue->setText(QString::number(connLimitFromSlider(value))); });
    limitRow->addWidget(m_connLimitSlider, 1);
    limitRow->addWidget(m_connLimitValue);
    limitLabel->setBuddy(m_connLimitSlider);
    grid->addLayout(limitRow, 2, 2);
    m_connLimitButton = new QPushButton(QStringLiteral("Применить"));
    m_connLimitButton->setToolTip(QStringLiteral("Применить лимит соединений (требует прав администратора и "
                                                 "перезапуска сервиса)"));
    connect(m_connLimitButton, &QPushButton::clicked, this, [this] {
        const int limit = connLimitFromSlider(m_connLimitSlider->value());
        m_connLimitButton->setEnabled(false);
        m_connLimitButton->setText(QStringLiteral("Применение…"));
        runAdmin({{QStringLiteral("op"), QStringLiteral("connection_limit")}, {QStringLiteral("limit"), limit},
                  {QStringLiteral("persist"), !m_draft}},
                 [this, limit](bool ok, const QString &error, bool permission) {
                     m_connLimitButton->setEnabled(true);
                     m_connLimitButton->setText(QStringLiteral("Применить"));
                     if (!ok) {
                         showOperationError(QStringLiteral("изменение лимита соединений WebAPI"), error, permission);
                         startLoader(false);
                         return;
                     }
                     m_connLimitSetting = limit;  // ядро сохранило лимит и в settings.json
                     if (m_draft)
                         m_settings.insert(QStringLiteral("webapi_connection_limit"), limit);
                     askRestart(QStringLiteral("Для применения лимита соединений требуется перезапустить "
                                               "Veyon Service. Перезапустить сейчас?"));
                 });
    });
    grid->addWidget(m_connLimitButton, 2, 3);

    auto *urlLabel = new QLabel(QStringLiteral("&URL:"));
    grid->addWidget(urlLabel, 1, 0, 1, 2);
    m_webapiUrl = new QLineEdit;
    m_webapiUrl->setToolTip(QStringLiteral("URL WebAPI сервера Veyon. Изменяется автоматически при смене порта."));
    urlLabel->setBuddy(m_webapiUrl);
    connect(m_portSpin, &QSpinBox::valueChanged, this,
            [this](int port) { m_webapiUrl->setText(QStringLiteral("http://localhost:%1/api/v1/").arg(port)); });
    grid->addWidget(m_webapiUrl, 1, 2, 1, 2);
    tabLayout->addWidget(m_webapiGroup);

    m_serviceGroup = new QGroupBox(QStringLiteral("Veyon Service"));
    auto *serviceGrid = new QGridLayout(m_serviceGroup);
    serviceGrid->addWidget(new QLabel(QStringLiteral("Состояние:")), 0, 0);
    m_serviceStatus = new QLabel(QStringLiteral("Загрузка..."));
    m_serviceStatus->setStyleSheet(QStringLiteral("font-weight: bold; color: gray; padding: 4px;"));
    m_serviceStatus->setAlignment(Qt::AlignLeft);
    serviceGrid->addWidget(m_serviceStatus, 0, 1, Qt::AlignLeft);
    auto *buttons = new QHBoxLayout;
    m_startButton = new QPushButton(QStringLiteral("Запустить"));
    connect(m_startButton, &QPushButton::clicked, this,
            [this] { serviceOperation(QStringLiteral("service_start"), QStringLiteral("● Запуск...")); });
    buttons->addWidget(m_startButton);
    m_stopButton = new QPushButton(QStringLiteral("Остановить"));
    connect(m_stopButton, &QPushButton::clicked, this, [this] {
        if (QMessageBox::question(this, QStringLiteral("Veyon Service"),
                                  QStringLiteral("Остановить Veyon Service?\nWebAPI и миниатюры перестанут работать."),
                                  QMessageBox::Yes | QMessageBox::No) != QMessageBox::Yes)
            return;
        serviceOperation(QStringLiteral("service_stop"), QStringLiteral("● Остановка..."));
    });
    buttons->addWidget(m_stopButton);
    m_restartButton = new QPushButton(QStringLiteral("Перезапустить"));
    connect(m_restartButton, &QPushButton::clicked, this,
            [this] { serviceOperation(QStringLiteral("service_restart"), QStringLiteral("● Перезапуск...")); });
    buttons->addWidget(m_restartButton);
    serviceGrid->addLayout(buttons, 1, 0, 1, 2);
    auto *registerRow = new QHBoxLayout;
    m_registerButton = new QPushButton(QStringLiteral("В автозапуск"));
    m_registerButton->setToolTip(QStringLiteral("Зарегистрировать Veyon Service для автозапуска при загрузке ОС"));
    connect(m_registerButton, &QPushButton::clicked, this, [this] {
        m_registerButton->setEnabled(false);
        runAdmin({{QStringLiteral("op"), QStringLiteral("service_register")}},
                 [this](bool ok, const QString &error, bool permission) {
                     m_registerButton->setEnabled(true);
                     if (ok)
                         QMessageBox::information(this, QStringLiteral("Автозапуск"),
                                                  QStringLiteral("Veyon Service зарегистрирован для автозапуска."));
                     else
                         showOperationError(QStringLiteral("регистрация сервиса в автозапуск"), error, permission);
                 });
    });
    registerRow->addWidget(m_registerButton);
    m_unregisterButton = new QPushButton(QStringLiteral("Убрать из автозапуска"));
    m_unregisterButton->setToolTip(QStringLiteral("Отменить автозапуск Veyon Service"));
    connect(m_unregisterButton, &QPushButton::clicked, this, [this] {
        if (QMessageBox::question(this, QStringLiteral("Автозапуск"), QStringLiteral("Убрать Veyon Service из автозапуска?"),
                                  QMessageBox::Yes | QMessageBox::No) != QMessageBox::Yes)
            return;
        m_unregisterButton->setEnabled(false);
        runAdmin({{QStringLiteral("op"), QStringLiteral("service_unregister")}},
                 [this](bool ok, const QString &error, bool permission) {
                     m_unregisterButton->setEnabled(true);
                     if (ok)
                         QMessageBox::information(this, QStringLiteral("Автозапуск"),
                                                  QStringLiteral("Veyon Service убран из автозапуска."));
                     else
                         showOperationError(QStringLiteral("отмена автозапуска сервиса"), error, permission);
                 });
    });
    registerRow->addWidget(m_unregisterButton);
    serviceGrid->addLayout(registerRow, 2, 0, 1, 2);
    tabLayout->addWidget(m_serviceGroup);
    tabLayout->addStretch();
    return tab;
}

// --- Вкладка «Ключи» -----------------------------------------------------------------------

QWidget *VeyonConfigWidget::buildKeysTab()
{
    auto *tab = new QWidget;
    auto *tabLayout = new QVBoxLayout(tab);
    tabLayout->setSpacing(10);
    auto *group = new QGroupBox(QStringLiteral("Ключи аутентификации"));
    auto *groupLayout = new QVBoxLayout(group);
    m_keysTable = new QTableWidget(0, 4);
    m_keysTable->setHorizontalHeaderLabels(
        {QStringLiteral("Имя"), QStringLiteral("Тип"), QStringLiteral("ID пары"), QStringLiteral("Группа доступа")});
    m_keysTable->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    m_keysTable->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    m_keysTable->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Stretch);
    m_keysTable->horizontalHeader()->setSectionResizeMode(3, QHeaderView::Stretch);
    m_keysTable->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_keysTable->setSelectionMode(QAbstractItemView::SingleSelection);
    m_keysTable->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_keysTable->setMinimumHeight(150);
    groupLayout->addWidget(m_keysTable);

    auto *buttons = new QHBoxLayout;
    auto addButton = [buttons](const QString &text, const QString &tip = {}) {
        auto *button = new QPushButton(text);
        if (!tip.isEmpty())
            button->setToolTip(tip);
        buttons->addWidget(button);
        return button;
    };
    m_createKey = addButton(QStringLiteral("Создать пару"));
    connect(m_createKey, &QPushButton::clicked, this, &VeyonConfigWidget::onCreateKey);
    m_deleteKey = addButton(QStringLiteral("Удалить"));
    connect(m_deleteKey, &QPushButton::clicked, this, &VeyonConfigWidget::onDeleteKey);
    m_exportKey = addButton(QStringLiteral("Экспорт"));
    connect(m_exportKey, &QPushButton::clicked, this, &VeyonConfigWidget::onExportKey);
    m_importKey = addButton(QStringLiteral("Импорт"));
    connect(m_importKey, &QPushButton::clicked, this, &VeyonConfigWidget::onImportKey);
    m_extractKey = addButton(QStringLiteral("Извлечь public"), QStringLiteral("Извлечь открытый ключ из закрытого"));
    connect(m_extractKey, &QPushButton::clicked, this, &VeyonConfigWidget::onExtractKey);
    m_groupKey = addButton(QStringLiteral("Группа"), QStringLiteral("Изменить группу доступа для выбранного ключа"));
    connect(m_groupKey, &QPushButton::clicked, this, &VeyonConfigWidget::onChangeGroup);
    groupLayout->addLayout(buttons);

    auto *activeRow = new QHBoxLayout;
    activeRow->addWidget(new QLabel(QStringLiteral("Активный ключ:")));
    m_keyCombo = new QComboBox;
    m_keyCombo->setMinimumWidth(150);
    m_keyCombo->setToolTip(QStringLiteral("Ключ, используемый для аутентификации при захвате миниатюр"));
    activeRow->addWidget(m_keyCombo);
    activeRow->addSpacing(20);
    activeRow->addWidget(new QLabel(QStringLiteral("Метод аутентификации:")));
    m_authMethod = new QLabel(QStringLiteral("-"));
    m_authMethod->setStyleSheet(QStringLiteral("font-weight: bold;"));
    activeRow->addWidget(m_authMethod);
    activeRow->addStretch();
    m_enableKeyAuth = new QPushButton(QStringLiteral("Включить аутентификацию по ключу"));
    m_enableKeyAuth->setToolTip(QStringLiteral("Установить метод аутентификации по ключу (Authentication/Method=1)"));
    connect(m_enableKeyAuth, &QPushButton::clicked, this, &VeyonConfigWidget::onEnableKeyAuth);
    activeRow->addWidget(m_enableKeyAuth);
    groupLayout->addLayout(activeRow);
    tabLayout->addWidget(group);
    tabLayout->addStretch();
    return tab;
}

// --- Вкладки «Диагностика» и «Установка» --------------------------------------------------

QWidget *VeyonConfigWidget::buildDiagnosticsTab()
{
    auto *tab = new QWidget;
    auto *tabLayout = new QVBoxLayout(tab);
    tabLayout->setSpacing(8);
    m_diagLabel = new QLabel(QStringLiteral("Нажмите «Проверить» для запуска диагностики."));
    m_diagLabel->setTextFormat(Qt::RichText);
    m_diagLabel->setWordWrap(true);
    m_diagLabel->setAlignment(Qt::AlignTop);
    tabLayout->addWidget(m_diagLabel);
    auto *check = new QPushButton(QStringLiteral("Проверить"));
    connect(check, &QPushButton::clicked, this, &VeyonConfigWidget::runDiagnostics);
    tabLayout->addWidget(check, 0, Qt::AlignLeft);
    tabLayout->addStretch();
    return tab;
}

QWidget *VeyonConfigWidget::buildInstallTab()
{
    auto *tab = new QWidget;
    auto *tabLayout = new QVBoxLayout(tab);
    tabLayout->setSpacing(10);

    m_installGroup = new QGroupBox(QStringLiteral("Установка Veyon (Linux)"));
    auto *installLayout = new QVBoxLayout(m_installGroup);
    auto *info = new QLabel(QStringLiteral("Установка пакетов Veyon через менеджер пакетов dnf."));
    info->setWordWrap(true);
    installLayout->addWidget(info);
    auto *packageRow = new QHBoxLayout;
    packageRow->addWidget(new QLabel(QStringLiteral("Пакеты:")));
    m_packageCombo = new QComboBox;
    m_packageCombo->addItem(QStringLiteral("Veyon (все пакеты)"), QStringLiteral("veyon veyon-core"));
    m_packageCombo->addItem(QStringLiteral("Veyon Core (только ядро)"), QStringLiteral("veyon-core"));
    m_packageCombo->setToolTip(QStringLiteral("Выбор пакета для установки"));
    packageRow->addWidget(m_packageCombo, 1);
    installLayout->addLayout(packageRow);
    auto *buttonRow = new QHBoxLayout;
    // Пакеты dnf на машине оператора МОС - этап K (сборка для МОС).
    for (const QString &text : {QStringLiteral("Установить"), QStringLiteral("Удалить"), QStringLiteral("Проверить наличие")}) {
        auto *button = new QPushButton(text);
        markPending(button, "K");
        buttonRow->addWidget(button);
    }
    installLayout->addLayout(buttonRow);
    auto *progress = new QProgressBar;
    progress->setVisible(false);
    installLayout->addWidget(progress);
    m_installLog = new QPlainTextEdit;
    m_installLog->setReadOnly(true);
    m_installLog->setMinimumHeight(100);
    m_installLog->setPlaceholderText(QStringLiteral("Вывод команд появится здесь..."));
    installLayout->addWidget(m_installLog, 1);
    tabLayout->addWidget(m_installGroup, 1);

    m_windowsGroup = new QGroupBox(QStringLiteral("Установка Veyon (Windows)"));
    auto *windowsLayout = new QVBoxLayout(m_windowsGroup);
    auto *windowsLabel = new QLabel(QStringLiteral("На Windows Veyon устанавливается через MSI-установщик.\n"
                                                   "Скачайте установщик с официального сайта: "
                                                   "<a href=\"https://veyon.io/download\">veyon.io/download</a>\n"
                                                   "и запустите от имени администратора."));
    windowsLabel->setWordWrap(true);
    windowsLabel->setOpenExternalLinks(true);
    windowsLabel->setTextFormat(Qt::RichText);
    windowsLayout->addWidget(windowsLabel);
    tabLayout->addWidget(m_windowsGroup);
#ifdef Q_OS_WIN
    m_installGroup->setVisible(false);
#else
    m_windowsGroup->setVisible(false);
#endif
    return tab;
}

// --- Загрузка -------------------------------------------------------------------------------

void VeyonConfigWidget::startLoader(bool blockUi)
{
    if (blockUi)
        setTabsEnabled(false);
    m_loadLabel->setText(QStringLiteral("Загрузка данных Veyon…"));
    m_loadLabel->setVisible(true);
    m_loadProgress->setVisible(true);
    m_connection->request(QByteArrayLiteral("GET"), QStringLiteral("/veyon/config"), {}, {}, this,
                          [this](const ApiResult &result) {
                              if (!result.ok) {
                                  m_serviceStatus->setText(QStringLiteral("недоступен"));
                                  finishLoading();
                                  return;
                              }
                              const QJsonObject data = result.object();
                              // Без veyon-cli данных нет; вкладки разблокируются, как после загрузки.
                              if (!data.value(QStringLiteral("cli")).toBool()) {
                                  finishLoading();
                                  return;
                              }
                              onLoaded(data);
                          },
                          LoadTimeoutMs);
}

void VeyonConfigWidget::finishLoading()
{
    setTabsEnabled(true);
    m_loadProgress->setVisible(false);
    m_loadLabel->setVisible(false);
    m_loaded = true;
    emit loaded();
}

void VeyonConfigWidget::onLoaded(const QJsonObject &data)
{
    m_loadLabel->setText(QStringLiteral("Загрузка данных Veyon…"));
    m_keysTable->setRowCount(0);
    for (const QJsonValue &value : data.value(QStringLiteral("keys_detailed")).toArray()) {
        const QJsonObject entry = value.toObject();
        const int row = m_keysTable->rowCount();
        m_keysTable->insertRow(row);
        m_keysTable->setItem(row, 0, new QTableWidgetItem(entry.value(QStringLiteral("name")).toString()));
        m_keysTable->setItem(row, 1, new QTableWidgetItem(entry.value(QStringLiteral("type")).toString()));
        m_keysTable->setItem(row, 2, new QTableWidgetItem(entry.value(QStringLiteral("pair_id")).toString()));
        m_keysTable->setItem(row, 3, new QTableWidgetItem(entry.value(QStringLiteral("group")).toString()));
    }
    QStringList keys;
    for (const QJsonValue &value : data.value(QStringLiteral("keys")).toArray())
        keys << value.toString();
    m_keyCombo->clear();
    m_keyCombo->addItems(keys);
    const int index = m_keyCombo->findText(m_settings.value(QStringLiteral("key_name")).toString());
    if (index >= 0)
        m_keyCombo->setCurrentIndex(index);
    else if (!keys.isEmpty())
        m_keyCombo->setCurrentIndex(0);

    {
        const QSignalBlocker blocker(m_webapiEnabled);
        m_webapiEnabled->setChecked(data.value(QStringLiteral("webapi_enabled")).toBool());
    }
    {
        const QSignalBlocker blocker(m_portSpin);
        m_portSpin->setValue(data.value(QStringLiteral("port")).toInt(11080));
    }
    // Лимит: сначала из настроек программы (мгновенно), иначе из конфигурации Veyon.
    int limit = m_connLimitSetting > 0 ? m_connLimitSetting
                                       : m_settings.value(QStringLiteral("webapi_connection_limit")).toInt(0);
    if (limit <= 0)
        limit = data.value(QStringLiteral("conn_limit")).toInt(32);
    const int slider = sliderFromConnLimit(limit);
    {
        const QSignalBlocker blocker(m_connLimitSlider);
        m_connLimitSlider->setValue(slider);
    }
    m_connLimitValue->setText(QString::number(connLimitFromSlider(slider)));
    {
        const QSignalBlocker blocker(m_transportCombo);
        const int index = m_transportCombo->findData(m_settings.value(QStringLiteral("transport")).toString());
        m_transportCombo->setCurrentIndex(index >= 0 ? index : 0);
    }
    updateTransportView();
    applyServiceStatus(data.value(QStringLiteral("service_status")).toString(QStringLiteral("unknown")));
    updateAuthMethod(data.value(QStringLiteral("auth_method")));
    finishLoading();
}

void VeyonConfigWidget::updateAuthMethod(const QJsonValue &method)
{
    const int value = method.isDouble() ? method.toInt() : -1;
    if (value == 1) {
        m_authMethod->setText(QStringLiteral("по ключу"));
        m_authMethod->setStyleSheet(QStringLiteral("font-weight: bold; color: green;"));
    } else if (value == 2) {
        m_authMethod->setText(QStringLiteral("по паролю"));
        m_authMethod->setStyleSheet(QStringLiteral("font-weight: bold; color: #b8860b;"));
    } else if (value == 0) {
        m_authMethod->setText(QStringLiteral("отключён"));
        m_authMethod->setStyleSheet(QStringLiteral("font-weight: bold; color: #b8860b;"));
    } else {
        m_authMethod->setText(QStringLiteral("неизвестно"));
        m_authMethod->setStyleSheet(QStringLiteral("font-weight: bold; color: gray;"));
    }
}

// --- Служба ---------------------------------------------------------------------------------

void VeyonConfigWidget::setStatusText(const QString &text, const QString &color)
{
    m_serviceStatus->setText(text);
    m_serviceStatus->setStyleSheet(QStringLiteral("font-weight: bold; color: %1; padding: 4px;").arg(color));
}

void VeyonConfigWidget::applyServiceStatus(const QString &status)
{
    // Кнопки доступны всегда (повышение прав по запросу); не запускать запущенную службу
    // и не останавливать остановленную.
    if (status == QLatin1String("running")) {
        setStatusText(QStringLiteral("● Запущен"), QStringLiteral("#27ae60"));
        m_startButton->setEnabled(false);
        m_stopButton->setEnabled(true);
    } else if (status == QLatin1String("stopped")) {
        setStatusText(QStringLiteral("● Остановлен"), QStringLiteral("#c0392b"));
        m_startButton->setEnabled(true);
        m_stopButton->setEnabled(false);
    } else {
        setStatusText(QStringLiteral("● %1").arg(status), QStringLiteral("gray"));
        m_startButton->setEnabled(true);
        m_stopButton->setEnabled(true);
    }
}

void VeyonConfigWidget::updateServiceStatus()
{
    m_serviceStatus->setText(QStringLiteral("● Проверка..."));
    m_connection->request(QByteArrayLiteral("GET"), QStringLiteral("/veyon/status"), {},
                          {{QStringLiteral("refresh"), QStringLiteral("true")}}, this, [this](const ApiResult &result) {
                              applyServiceStatus(result.ok ? result.object().value(QStringLiteral("service")).toString()
                                                           : QStringLiteral("unknown"));
                          });
}

void VeyonConfigWidget::runAdmin(const QJsonObject &body, const std::function<void(bool, const QString &, bool)> &done)
{
    const QString op = body.value(QStringLiteral("op")).toString();
    m_connection->request(QByteArrayLiteral("POST"), QStringLiteral("/veyon/admin"), body, {}, this,
                          [this, done, op](const ApiResult &result) {
                              const QJsonObject data = result.object();
                              const bool ok = result.ok && data.value(QStringLiteral("ok")).toBool();
                              const QString error = result.ok ? data.value(QStringLiteral("error")).toString() : result.message;
                              done(ok, error, data.value(QStringLiteral("permission")).toBool());
                              emit operationFinished(op, ok);
                          },
                          AdminTimeoutMs);
}

void VeyonConfigWidget::showOperationError(const QString &operation, const QString &error, bool permission)
{
    if (permission) {
        // Обычно пользователь отклонил запрос авторизации.
        const QString detail = error.isEmpty() ? QString() : QStringLiteral("\n\n") + error;
        QMessageBox::warning(this, QStringLiteral("Недостаточно прав"),
                             QStringLiteral("Не удалось выполнить: %1.\n\nОперация требует прав администратора.%2")
                                 .arg(operation, detail));
        return;
    }
    QMessageBox::warning(this, QStringLiteral("Ошибка"),
                         error.isEmpty() ? QStringLiteral("Не удалось выполнить: %1.").arg(operation)
                                         : QStringLiteral("Не удалось выполнить: %1.\n%2").arg(operation, error));
}

void VeyonConfigWidget::serviceOperation(const QString &op, const QString &statusText)
{
    setStatusText(statusText, QStringLiteral("gray"));
    m_startButton->setEnabled(false);
    m_stopButton->setEnabled(false);
    runAdmin({{QStringLiteral("op"), op}}, [this, op](bool ok, const QString &error, bool permission) {
        if (!ok) {
            static const QHash<QString, QString> names{{QStringLiteral("service_start"), QStringLiteral("запуск")},
                                                       {QStringLiteral("service_stop"), QStringLiteral("остановка")},
                                                       {QStringLiteral("service_restart"), QStringLiteral("перезапуск")}};
            showOperationError(QStringLiteral("%1 Veyon Service").arg(names.value(op, op)), error, permission);
        }
        QTimer::singleShot(3000, this, &VeyonConfigWidget::updateServiceStatus);
    });
}

void VeyonConfigWidget::askRestart(const QString &text)
{
    if (QMessageBox::question(this, QStringLiteral("Перезапуск сервиса"), text, QMessageBox::Yes | QMessageBox::No,
                              QMessageBox::Yes) == QMessageBox::Yes)
        QTimer::singleShot(500, this,
                           [this] { serviceOperation(QStringLiteral("service_restart"), QStringLiteral("● Перезапуск...")); });
}

// --- Ключи ----------------------------------------------------------------------------------

QString VeyonConfigWidget::selectedKeyName() const
{
    const int row = m_keysTable->currentRow();
    const QTableWidgetItem *item = row >= 0 ? m_keysTable->item(row, 0) : nullptr;
    return item ? item->text() : QString();
}

QString VeyonConfigWidget::selectedKeyType() const
{
    const int row = m_keysTable->currentRow();
    const QTableWidgetItem *item = row >= 0 ? m_keysTable->item(row, 1) : nullptr;
    return item ? item->text() : QString();
}

void VeyonConfigWidget::setKeyButtonsEnabled(bool enabled)
{
    for (QPushButton *button : {m_createKey, m_deleteKey, m_exportKey, m_importKey, m_extractKey, m_groupKey})
        button->setEnabled(enabled);
}

void VeyonConfigWidget::onKeyOpDone(bool ok, const QString &operation, const QString &error, bool permission, bool reload)
{
    setKeyButtonsEnabled(true);
    if (!ok) {
        showOperationError(operation, error, permission);
        return;
    }
    if (reload)
        reloadKeys();
}

void VeyonConfigWidget::reloadKeys()
{
    // Вкладки остаются активными, виден только индикатор.
    m_loadLabel->setText(QStringLiteral("Обновление списка ключей…"));
    m_loadLabel->setVisible(true);
    m_loadProgress->setVisible(true);
    m_connection->request(QByteArrayLiteral("GET"), QStringLiteral("/veyon/config"), {}, {}, this,
                          [this](const ApiResult &result) {
                              if (result.ok && result.object().value(QStringLiteral("cli")).toBool())
                                  onLoaded(result.object());
                              else
                                  finishLoading();
                          },
                          LoadTimeoutMs);
}

void VeyonConfigWidget::onCreateKey()
{
    bool ok = false;
    const QString name = QInputDialog::getText(this, QStringLiteral("Создать пару ключей"), QStringLiteral("Имя ключа:"),
                                               QLineEdit::Normal, QStringLiteral("teacher"), &ok)
                             .trimmed();
    if (!ok || name.isEmpty())
        return;
    m_createKey->setEnabled(false);
    runAdmin({{QStringLiteral("op"), QStringLiteral("key_create")}, {QStringLiteral("name"), name}},
             [this, name](bool done, const QString &error, bool permission) {
                 onKeyOpDone(done, QStringLiteral("создание ключа '%1'").arg(name), error, permission);
             });
}

void VeyonConfigWidget::onDeleteKey()
{
    const QString name = selectedKeyName();
    QString type = selectedKeyType();
    if (name.isEmpty()) {
        QMessageBox::information(this, QStringLiteral("Удалить ключ"), QStringLiteral("Выберите ключ в таблице."));
        return;
    }
    if (type.isEmpty())
        type = QStringLiteral("private");
    if (QMessageBox::question(this, QStringLiteral("Удалить ключ"),
                              QStringLiteral("Удалить ключ '%1/%2'?\nЭто действие нельзя отменить.").arg(name, type),
                              QMessageBox::Yes | QMessageBox::No) != QMessageBox::Yes)
        return;
    m_deleteKey->setEnabled(false);
    runAdmin({{QStringLiteral("op"), QStringLiteral("key_delete")}, {QStringLiteral("name"), name}, {QStringLiteral("type"), type}},
             [this, name, type](bool done, const QString &error, bool permission) {
                 onKeyOpDone(done, QStringLiteral("удаление ключа '%1/%2'").arg(name, type), error, permission);
             });
}

void VeyonConfigWidget::onExportKey()
{
    const QString name = selectedKeyName();
    const QString type = selectedKeyType();
    if (name.isEmpty() || type.isEmpty()) {
        QMessageBox::information(this, QStringLiteral("Экспорт"), QStringLiteral("Выберите ключ в таблице."));
        return;
    }
    const QString path = QFileDialog::getSaveFileName(this, QStringLiteral("Экспорт ключа"),
                                                      QStringLiteral("%1_%2_key.pem").arg(name, type),
                                                      QStringLiteral("PEM files (*.pem);;All files (*)"));
    if (path.isEmpty())
        return;
    m_exportKey->setEnabled(false);
    runAdmin({{QStringLiteral("op"), QStringLiteral("key_export")},
              {QStringLiteral("name"), name},
              {QStringLiteral("type"), type},
              {QStringLiteral("path"), QDir::toNativeSeparators(path)}},
             [this, name, type, path](bool done, const QString &error, bool permission) {
                 m_exportKey->setEnabled(true);
                 if (done)
                     QMessageBox::information(this, QStringLiteral("Экспорт"),
                                              QStringLiteral("Ключ %1/%2 экспортирован в:\n%3").arg(name, type, path));
                 else
                     showOperationError(QStringLiteral("экспорт ключа '%1/%2'").arg(name, type), error, permission);
             });
}

void VeyonConfigWidget::onImportKey()
{
    const QString path = QFileDialog::getOpenFileName(this, QStringLiteral("Импорт ключа"), QString(),
                                                      QStringLiteral("PEM files (*.pem);;All files (*)"));
    if (path.isEmpty())
        return;
    static const QRegularExpression pattern(QStringLiteral("^(.+?)_(private|public)_key\\.pem$"),
                                            QRegularExpression::CaseInsensitiveOption);
    const QRegularExpressionMatch match = pattern.match(QFileInfo(path).fileName());
    QString name;
    QString type;
    bool showInfo = false;
    if (match.hasMatch()) {
        name = match.captured(1);
        type = match.captured(2).toLower();
        showInfo = true;
    } else {
        bool ok = false;
        name = QInputDialog::getText(this, QStringLiteral("Имя ключа"), QStringLiteral("Имя для ключа:"), QLineEdit::Normal,
                                     QStringLiteral("imported"), &ok);
        if (!ok || name.trimmed().isEmpty()) {
            if (ok)
                QMessageBox::warning(this, QStringLiteral("Ошибка"), QStringLiteral("Имя ключа не может быть пустым."));
            return;
        }
        name = name.trimmed();
        type = QInputDialog::getItem(this, QStringLiteral("Тип ключа"), QStringLiteral("Тип импортируемого ключа:"),
                                     {QStringLiteral("private"), QStringLiteral("public")}, 0, false, &ok);
        if (!ok || type.isEmpty())
            return;
    }
    m_importKey->setEnabled(false);
    runAdmin({{QStringLiteral("op"), QStringLiteral("key_import")},
              {QStringLiteral("name"), name},
              {QStringLiteral("type"), type},
              {QStringLiteral("path"), QDir::toNativeSeparators(path)}},
             [this, name, type, path, showInfo](bool done, const QString &error, bool permission) {
                 m_importKey->setEnabled(true);
                 if (!done) {
                     showOperationError(QStringLiteral("импорт ключа '%1/%2'").arg(name, type), error, permission);
                     return;
                 }
                 reloadKeys();
                 if (showInfo)
                     QMessageBox::information(this, QStringLiteral("Импорт"),
                                              QStringLiteral("Ключ '%1/%2' импортирован из:\n%3").arg(name, type, path));
             });
}

void VeyonConfigWidget::onExtractKey()
{
    const QString name = selectedKeyName();
    if (name.isEmpty()) {
        QMessageBox::information(this, QStringLiteral("Извлечь public"), QStringLiteral("Выберите ключ в таблице."));
        return;
    }
    m_extractKey->setEnabled(false);
    runAdmin({{QStringLiteral("op"), QStringLiteral("key_extract")}, {QStringLiteral("name"), name}},
             [this, name](bool done, const QString &error, bool permission) {
                 m_extractKey->setEnabled(true);
                 if (done) {
                     reloadKeys();
                     QMessageBox::information(this, QStringLiteral("Извлечение"),
                                              QStringLiteral("Открытый ключ '%1' извлечён.").arg(name));
                 } else {
                     showOperationError(QStringLiteral("извлечение открытого ключа '%1'").arg(name), error, permission);
                 }
             });
}

void VeyonConfigWidget::onChangeGroup()
{
    const QString name = selectedKeyName();
    const QString type = selectedKeyType();
    if (name.isEmpty() || type.isEmpty()) {
        QMessageBox::information(this, QStringLiteral("Группа доступа"), QStringLiteral("Выберите ключ в таблице."));
        return;
    }
    const QTableWidgetItem *groupItem = m_keysTable->item(m_keysTable->currentRow(), 3);
    const QString current = groupItem ? groupItem->text() : QString();
    m_groupKey->setEnabled(false);
    m_connection->request(QByteArrayLiteral("GET"), QStringLiteral("/veyon/groups"), {}, {}, this,
                          [this, name, type, current](const ApiResult &result) {
                              m_groupKey->setEnabled(true);
                              QStringList groups;
                              for (const QJsonValue &value : result.object().value(QStringLiteral("groups")).toArray())
                                  groups << value.toString();
                              // Текущая группа («BUILTIN\Пользователи») может отличаться формой от имён
                              // списка («Пользователи»): поиск по нормализованному имени.
                              auto normalize = [](QString group) {
                                  group.replace(QStringLiteral("BUILTIN\\"), QString());
                                  return group.section(QLatin1Char('\\'), -1).trimmed().toLower();
                              };
                              int currentIndex = 0;
                              bool found = false;
                              for (int i = 0; i < groups.size(); ++i) {
                                  if (normalize(groups[i]) == normalize(current)) {
                                      currentIndex = i;
                                      found = true;
                                      break;
                                  }
                              }
                              if (!current.isEmpty() && !found) {
                                  groups.prepend(current);
                                  currentIndex = 0;
                              }
                              bool ok = false;
                              const QString group =
                                  QInputDialog::getItem(this, QStringLiteral("Группа доступа"),
                                                        QStringLiteral("Группа доступа для ключа '%1/%2':").arg(name, type),
                                                        groups, currentIndex, true, &ok)
                                      .trimmed();
                              if (!ok || group.isEmpty())
                                  return;
                              m_groupKey->setEnabled(false);
                              runAdmin({{QStringLiteral("op"), QStringLiteral("key_group")},
                                        {QStringLiteral("name"), name},
                                        {QStringLiteral("type"), type},
                                        {QStringLiteral("group"), group}},
                                       [this, name, type, group](bool done, const QString &error, bool permission) {
                                           if (!done) {
                                               onKeyOpDone(false,
                                                           QStringLiteral("изменение группы доступа для '%1/%2'").arg(name, type),
                                                           error, permission);
                                               return;
                                           }
                                           onKeyOpDone(true, {}, {}, false);
                                           QMessageBox::information(
                                               this, QStringLiteral("Группа доступа"),
                                               QStringLiteral("Группа доступа для ключа '%1/%2' изменена на '%3'.\n\n"
                                                              "Если ключ отображается как «???» или группа пустая - текущий "
                                                              "пользователь не входит в выбранную группу: читать ключ могут "
                                                              "только её члены и Администраторы (ограничение Veyon).")
                                                   .arg(name, type, group));
                                       });
                          },
                          LoadTimeoutMs);
}

void VeyonConfigWidget::onEnableKeyAuth()
{
    const QString active = m_settings.value(QStringLiteral("key_name")).toString().isEmpty()
                               ? m_keyCombo->currentText().trimmed()
                               : m_settings.value(QStringLiteral("key_name")).toString();
    if (active.isEmpty()) {
        QMessageBox::warning(this, QStringLiteral("Аутентификация по ключу"),
                             QStringLiteral("Не выбран активный ключ. Сначала создайте или выберите пару ключей."));
        return;
    }
    m_enableKeyAuth->setEnabled(false);
    m_enableKeyAuth->setText(QStringLiteral("Включение…"));
    runAdmin({{QStringLiteral("op"), QStringLiteral("auth_key_file")}}, [this](bool ok, const QString &error, bool permission) {
        m_enableKeyAuth->setEnabled(true);
        m_enableKeyAuth->setText(QStringLiteral("Включить аутентификацию по ключу"));
        if (ok) {
            updateAuthMethod(1);
            QMessageBox::information(this, QStringLiteral("Аутентификация по ключу"),
                                     QStringLiteral("Метод аутентификации по ключу включён (Authentication/Method=1)."));
        } else {
            startLoader(false);  // фактический метод
            showOperationError(QStringLiteral("включение метода аутентификации по ключу"), error, permission);
        }
    });
}

// --- Диагностика и сохранение ----------------------------------------------------------------

void VeyonConfigWidget::runDiagnostics()
{
    m_diagLabel->setText(QStringLiteral("Проверка..."));
    const QJsonObject body{{QStringLiteral("webapi_url"), m_webapiUrl->text().trimmed()},
                           {QStringLiteral("port"), QString::number(m_portSpin->value())},
                           {QStringLiteral("key_name"), m_keyCombo->currentText().trimmed()}};
    m_connection->request(QByteArrayLiteral("POST"), QStringLiteral("/veyon/diagnostics"), body, {}, this,
                          [this](const ApiResult &result) {
                              if (!result.ok) {
                                  m_diagLabel->setText(result.message.toHtmlEscaped());
                                  return;
                              }
                              const QString ok = imgTag(iconDataUri(QStringLiteral("result_success")));
                              const QString failed = imgTag(iconDataUri(QStringLiteral("result_failure")));
                              QStringList lines;
                              for (const QJsonValue &value : result.object().value(QStringLiteral("lines")).toArray()) {
                                  const QJsonObject line = value.toObject();
                                  lines << QStringLiteral("%1 <b>%2:</b> %3")
                                               .arg(line.value(QStringLiteral("ok")).toBool() ? ok : failed,
                                                    line.value(QStringLiteral("label")).toString().toHtmlEscaped(),
                                                    line.value(QStringLiteral("text")).toString().toHtmlEscaped());
                              }
                              m_diagLabel->setText(lines.join(QStringLiteral("<br>")));
                          },
                          LoadTimeoutMs);
}

bool VeyonConfigWidget::isConfigured() const
{
    if (!m_loaded || m_keysTable->rowCount() == 0)
        return false;
    QString active = m_keyCombo->currentText().trimmed();
    if (active.isEmpty())
        active = m_settings.value(QStringLiteral("key_name")).toString();
    for (int row = 0; row < m_keysTable->rowCount(); ++row) {
        if (m_keysTable->item(row, 0) && m_keysTable->item(row, 0)->text() == active)
            return true;
    }
    return false;
}

QJsonObject VeyonConfigWidget::draftSettings() const
{
    QJsonObject settings;
    for (const QString &key : {QStringLiteral("webapi_url"), QStringLiteral("transport"),
                               QStringLiteral("webapi_connection_limit"), QStringLiteral("server_port")}) {
        if (m_settings.contains(key))
            settings.insert(key, m_settings.value(key));
    }
    settings.insert(QStringLiteral("webapi_url"), m_webapiUrl->text().trimmed());
    settings.insert(QStringLiteral("key_name"), m_keyCombo->currentText().trimmed());
    return settings;
}

void VeyonConfigWidget::save(const std::function<void(bool, const QString &)> &done)
{
    if (m_draft) {
        done(true, QString());
        return;
    }
    const QJsonObject body{{QStringLiteral("webapi_url"), m_webapiUrl->text().trimmed()},
                           {QStringLiteral("key_name"), m_keyCombo->currentText().trimmed()}};
    m_connection->request(QByteArrayLiteral("PUT"), QStringLiteral("/veyon/settings"), body, {}, this,
                          [done](const ApiResult &result) { done(result.ok, result.message); });
}

// --- Окно -----------------------------------------------------------------------------------

VeyonSettingsDialog::VeyonSettingsDialog(CoreConnection *connection, QWidget *parent) : QDialog(parent), m_connection(connection)
{
    setSizeGripEnabled(true);
    setWindowTitle(QStringLiteral("Настройки Veyon"));
    setMinimumWidth(540);
    setMinimumHeight(420);
    auto *layout = new QVBoxLayout(this);
    m_widget = new VeyonConfigWidget(connection, this);
    layout->addWidget(m_widget);
    // Вкладка «Миниатюры» - последняя: номера остальных вкладок (Page) не меняются.
    auto *scroll = new QScrollArea;
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    auto *page = new QWidget;
    auto *pageLayout = new QVBoxLayout(page);
    m_thumbnailsHint = new HintLabel;
    pageLayout->addWidget(m_thumbnailsHint);
    m_thumbnails = new ThumbnailConnectionWidget(QStringLiteral("veyon"));
    pageLayout->addWidget(m_thumbnails);
    pageLayout->addStretch();
    scroll->setWidget(page);
    m_thumbnailsPage = scroll;
    m_thumbnails->setEnabled(false);
    m_widget->tabs()->addTab(m_thumbnailsPage, QStringLiteral("Миниатюры"));
    connect(m_widget->transportCombo(), &QComboBox::currentIndexChanged, this, &VeyonSettingsDialog::updateThumbnailsHint);
    updateThumbnailsHint();
    if (m_connection) {
        m_connection->get(QStringLiteral("/thumbnails/settings"), this, [this](const ApiResult &result) {
            if (!result.ok)
                return;
            const QJsonObject state = result.object();
            const QJsonObject thumbnails = state.value(QStringLiteral("settings")).toObject();
            m_thumbnails->setValues(thumbnails.value(QStringLiteral("veyon")).toObject(),
                                    thumbnails.value(QStringLiteral("resources")).toObject()
                                        .value(QStringLiteral("max_session_records")).toInt(256));
            m_thumbnails->setHostCount(state.value(QStringLiteral("hosts")).toObject().value(QStringLiteral("veyon")).toInt());
            m_thumbnails->setMachineLocked(!m_connection->canManageMachine());
            m_thumbnails->setEnabled(true);
            m_thumbnailsLoaded = true;
        });
    }
    auto *buttons = new QDialogButtonBox;
    m_saveButton = buttons->addButton(QStringLiteral("Сохранить"), QDialogButtonBox::AcceptRole);
    m_cancelButton = buttons->addButton(QStringLiteral("Отмена"), QDialogButtonBox::RejectRole);
    connect(buttons, &QDialogButtonBox::accepted, this, &VeyonSettingsDialog::onSave);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    layout->addWidget(buttons);
}

void VeyonSettingsDialog::showThumbnailsTab()
{
    m_widget->tabs()->setCurrentWidget(m_thumbnailsPage);
}

void VeyonSettingsDialog::updateThumbnailsHint()
{
    // Лимиты действуют только при прямом подключении; при WebAPI - лимит соединений WebAPI.
    const bool direct = m_widget->transportCombo()->currentData().toString() == QLatin1String("native");
    m_thumbnailsHint->setText(QStringLiteral("Выбран способ связи через WebAPI: миниатюры Veyon идут через WebAPI локальной "
                                             "службы Veyon, для них действует лимит соединений на вкладке «Подключение». "
                                             "Лимиты ниже применятся при способе «Напрямую»."));
    m_thumbnailsHint->setVisible(!direct);
}

void VeyonSettingsDialog::saveThumbnails()
{
    // Лимиты миниатюр - параметры машины: без прав они только для просмотра и не отправляются.
    if (!m_thumbnailsLoaded || !m_connection || !m_connection->canManageMachine()) {
        accept();
        return;
    }
    const QJsonObject body{{QStringLiteral("changes"), QJsonObject{{QStringLiteral("veyon"), m_thumbnails->values()}}}};
    m_connection->request(QByteArrayLiteral("PUT"), QStringLiteral("/thumbnails/settings"), body, {}, this,
                          [this](const ApiResult &result) {
                              if (result.ok) {
                                  accept();
                                  return;
                              }
                              m_saveButton->setEnabled(true);
                              m_cancelButton->setEnabled(true);
                              showThumbnailsTab();
                              QMessageBox::warning(this, QStringLiteral("Миниатюры Veyon"),
                                                   QStringLiteral("Не удалось сохранить лимиты миниатюр: %1").arg(result.message));
                          });
}

void VeyonSettingsDialog::onSave()
{
    m_saveButton->setEnabled(false);
    m_cancelButton->setEnabled(false);
    m_widget->save([this](bool ok, const QString &error) {
        if (ok) {
            saveThumbnails();
            return;
        }
        m_saveButton->setEnabled(true);
        m_cancelButton->setEnabled(true);
        QMessageBox::critical(this, QStringLiteral("Сохранение Veyon"),
                              error.isEmpty() ? QStringLiteral("Не удалось сохранить настройки Veyon.") : error);
    });
}

} // namespace dno
