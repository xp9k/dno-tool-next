#include "ui/settings/webserverdialog.h"
#include "core/sessionuser.h"
#include "core/coreconnection.h"
#include "ui/common/machinelock.h"
#include "ui/settings/configwidgets.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDateTime>
#include <QDesktopServices>
#include <QFile>
#include <QFileDialog>
#include <QFormLayout>
#include <QFrame>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QRegularExpression>
#include <QScrollArea>
#include <QSizePolicy>
#include <QSlider>
#include <QSpinBox>
#include <QStyledItemDelegate>
#include <QTabWidget>
#include <QTableWidget>
#include <QUrl>
#include <QVBoxLayout>

namespace dno {

namespace {

constexpr int PasswordRole = Qt::UserRole + 6;
const QString PasswordMask = QStringLiteral("********");

// Колонка «Пароль»: точки в ячейке, настоящее значение - только в редакторе.
class PasswordDelegate : public QStyledItemDelegate
{
public:
    using QStyledItemDelegate::QStyledItemDelegate;

    QString displayText(const QVariant &value, const QLocale &) const override
    {
        const QString text = value.toString();
        return text.isEmpty() ? QString() : QString(std::min(text.size(), qsizetype(16)), QChar(0x2022));
    }
    QWidget *createEditor(QWidget *parent, const QStyleOptionViewItem &, const QModelIndex &) const override
    {
        auto *editor = new QLineEdit(parent);
        editor->setEchoMode(QLineEdit::Password);
        return editor;
    }
    void setEditorData(QWidget *editor, const QModelIndex &index) const override
    {
        static_cast<QLineEdit *>(editor)->setText(index.data(PasswordRole).toString());
    }
    void setModelData(QWidget *editor, QAbstractItemModel *model, const QModelIndex &index) const override
    {
        const QString value = static_cast<QLineEdit *>(editor)->text();
        model->setData(index, value, PasswordRole);
        model->setData(index, value, Qt::EditRole);
    }
};

QStringList splitNames(const QString &text)
{
    QString normalized = text;
    normalized.replace(QLatin1Char(','), QLatin1Char(' '));
    return normalized.split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts);
}

} // namespace

WebServerDialog::WebServerDialog(CoreConnection *connection, QWidget *parent)
    : QDialog(parent), m_connection(connection),
      m_ttlLabels({QStringLiteral("∞"), QStringLiteral("10м"), QStringLiteral("30м"), QStringLiteral("1ч"), QStringLiteral("3ч"),
                   QStringLiteral("6ч"), QStringLiteral("12ч"), QStringLiteral("24ч")})
{
    setSizeGripEnabled(true);
    setWindowTitle(QStringLiteral("Веб-сервер управления"));
    setMinimumWidth(520);
    buildUi();
    load();
    // Пользователь службы без прав администратора: параметры веб-сервера только для просмотра.
    if (connection && !connection->canManageMachine()) {
        setWindowTitle(windowTitle() + QStringLiteral(" (только просмотр)"));
        auto lock = [this] { lockForViewing(this, {m_closeButton}); };
        connect(this, &WebServerDialog::loaded, this, lock);
        lock();
    }
}

void WebServerDialog::buildUi()
{
    auto *layout = new QVBoxLayout(this);
    auto *statusBox = new QGroupBox(QStringLiteral("Статус"));
    auto *statusLayout = new QHBoxLayout(statusBox);
    m_statusLabel = new QLabel(QStringLiteral("Не запущен"));
    m_statusLabel->setStyleSheet(QStringLiteral("font-weight: bold;"));
    statusLayout->addWidget(m_statusLabel, 1);
    m_toggleButton = new QPushButton(QStringLiteral("Запустить"));
    connect(m_toggleButton, &QPushButton::clicked, this, &WebServerDialog::toggleServer);
    statusLayout->addWidget(m_toggleButton);
    m_openButton = new QPushButton(QStringLiteral("Открыть в браузере"));
    connect(m_openButton, &QPushButton::clicked, this, [this] { sessionuser::openUrl(QUrl(m_url + QLatin1Char('/'))); });
    statusLayout->addWidget(m_openButton);
    layout->addWidget(statusBox);
    // Порт занят другим сервером (служба, программа другого пользователя): причина и свободный порт.
    auto *conflictRow = new QHBoxLayout;
    m_conflictLabel = new QLabel;
    m_conflictLabel->setWordWrap(true);
    m_conflictLabel->setStyleSheet(QStringLiteral("color: #c0392b;"));
    m_usePortButton = new QPushButton;
    connect(m_usePortButton, &QPushButton::clicked, this, &WebServerDialog::useSuggestedPort);
    conflictRow->addWidget(m_conflictLabel, 1);
    conflictRow->addWidget(m_usePortButton);
    layout->addLayout(conflictRow);
    m_conflictLabel->hide();
    m_usePortButton->hide();

    // Основное: запуск, адрес и пользователи.
    auto *mainTab = new QWidget;
    auto *mainLayout = new QVBoxLayout(mainTab);
    auto *mainForm = new QFormLayout;
    mainLayout->addLayout(mainForm);
    m_enabled = new QCheckBox(QStringLiteral("Запускать при старте приложения"));
    mainForm->addRow(m_enabled);
    m_host = new QLineEdit;
    m_host->setPlaceholderText(QStringLiteral("0.0.0.0"));
    mainForm->addRow(QStringLiteral("Адрес:"), m_host);
    m_port = new QSpinBox;
    m_port->setRange(1, 65535);
    m_port->setValue(8765);
    mainForm->addRow(QStringLiteral("Порт:"), m_port);
    auto *usersBox = new QGroupBox(QStringLiteral("Пользователи"));
    auto *usersLayout = new QVBoxLayout(usersBox);
    auto *usersHint = new QLabel(QStringLiteral("Без пользователей сервер запускается, только если включён вход через LDAP.\n"
                                                "Каждый пользователь видит только свои задания и результаты."));
    usersHint->setWordWrap(true);
    usersLayout->addWidget(usersHint);
    m_users = new QTableWidget(0, 2);
    m_users->setHorizontalHeaderLabels({QStringLiteral("Логин"), QStringLiteral("Пароль")});
    m_users->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    m_users->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
    m_users->verticalHeader()->setVisible(false);
    m_users->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_users->setItemDelegateForColumn(1, new PasswordDelegate(this));
    usersLayout->addWidget(m_users);
    auto *usersButtons = new QHBoxLayout;
    auto *addUser = new QPushButton(QStringLiteral("Добавить"));
    connect(addUser, &QPushButton::clicked, this, [this] { this->addUser(QString(), QString()); });
    auto *deleteUser = new QPushButton(QStringLiteral("Удалить"));
    connect(deleteUser, &QPushButton::clicked, this, [this] {
        QList<int> rows;
        for (const QModelIndex &index : m_users->selectionModel()->selectedRows())
            rows.append(index.row());
        std::sort(rows.begin(), rows.end(), std::greater<int>());
        for (int row : rows)
            m_users->removeRow(row);
    });
    usersButtons->addStretch(1);
    usersButtons->addWidget(addUser);
    usersButtons->addWidget(deleteUser);
    usersLayout->addLayout(usersButtons);
    mainLayout->addWidget(usersBox, 1);

    // Дополнительно: прокси, потоки и хранение результатов.
    auto *advancedTab = new QWidget;
    auto *advancedLayout = new QVBoxLayout(advancedTab);
    auto *form = new QFormLayout;
    advancedLayout->addLayout(form);
    advancedLayout->addStretch(1);
    m_publicUrl = new QLineEdit;
    m_publicUrl->setPlaceholderText(QStringLiteral("https://example.org/dno"));
    m_publicUrl->setToolTip(QStringLiteral(
        "Внешний HTTPS адрес reverse proxy для VNC-ссылок нод. Proxy должен передавать WebSocket и удалять префикс пути. "
        "Пустое поле использует прямой адрес встроенного сервера."));
    form->addRow(QStringLiteral("Внешний HTTPS URL:"), m_publicUrl);
    auto *poolHint = new QLabel(QStringLiteral("Размеры пулов потоков (статусы, команды, миниатюры, RFB-мост, камеры) задаются "
                                               "в окне «Настройки ядра», вкладка «Сеть и ресурсы». Применяются сразу."));
    poolHint->setWordWrap(true);
    poolHint->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Maximum);
    form->addRow(poolHint);
    auto *general = new QPushButton(QStringLiteral("Настройки ядра - размеры пулов потоков"));
    connect(general, &QPushButton::clicked, this, [this] {
        if (m_openGeneral)
            m_openGeneral();
    });
    form->addRow(general);
    // Ссылка на единое окно настроек миниатюр.
    auto *thumbnailLink = new QWidget;
    thumbnailLink->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Maximum);
    auto *thumbnailLayout = new QVBoxLayout(thumbnailLink);
    thumbnailLayout->setContentsMargins(0, 0, 0, 0);
    auto *thumbnailInfo = new QLabel(QStringLiteral("Источник, интервал, размер и сжатие - в едином разделе «Настройки - Миниатюры экранов»."));
    thumbnailInfo->setWordWrap(true);
    thumbnailInfo->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Maximum);
    thumbnailLayout->addWidget(thumbnailInfo);
    auto *thumbnails = new QPushButton(QStringLiteral("Настройки миниатюр экранов"));
    thumbnails->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
    connect(thumbnails, &QPushButton::clicked, this, [this] {
        if (m_openThumbnails)
            m_openThumbnails();
    });
    thumbnailLayout->addWidget(thumbnails);
    thumbnailLayout->addStretch(1);
    form->addRow(thumbnailLink);
    m_ttlSlider = new QSlider(Qt::Horizontal);
    m_ttlSlider->setRange(0, int(m_ttlSteps.size()) - 1);
    m_ttlSlider->setSingleStep(1);
    m_ttlSlider->setPageStep(1);
    m_ttlLabel = new QLabel;
    m_ttlLabel->setMinimumWidth(36);
    m_ttlLabel->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    connect(m_ttlSlider, &QSlider::valueChanged, this, [this](int value) { m_ttlLabel->setText(m_ttlLabels.value(value)); });
    auto *ttlWidget = new QWidget;
    auto *ttlLayout = new QHBoxLayout(ttlWidget);
    ttlLayout->setContentsMargins(0, 0, 0, 0);
    ttlLayout->addWidget(m_ttlSlider, 1);
    ttlLayout->addWidget(m_ttlLabel);
    form->addRow(QStringLiteral("Хранить результаты заданий:"), ttlWidget);

    m_tabs = new QTabWidget;
    m_tabs->addTab(mainTab, QStringLiteral("Основное"));
    m_tabs->addTab(buildTlsTab(), QStringLiteral("HTTPS"));
    m_tabs->addTab(buildLdapTab(), QStringLiteral("LDAP"));
    m_tabs->addTab(advancedTab, QStringLiteral("Дополнительно"));
    layout->addWidget(m_tabs, 1);
    auto *buttons = new QHBoxLayout;
    m_saveButton = new QPushButton(QStringLiteral("Сохранить"));
    connect(m_saveButton, &QPushButton::clicked, this, &WebServerDialog::save);
    m_closeButton = new QPushButton(QStringLiteral("Закрыть"));
    connect(m_closeButton, &QPushButton::clicked, this, &QDialog::accept);
    buttons->addStretch(1);
    buttons->addWidget(m_saveButton);
    buttons->addWidget(m_closeButton);
    layout->addLayout(buttons);
}

QWidget *WebServerDialog::fileRow(QLineEdit *edit, const QString &title, bool refreshTls)
{
    auto *row = new QWidget;
    auto *layout = new QHBoxLayout(row);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->addWidget(edit, 1);
    auto *browse = new QPushButton(QStringLiteral("Обзор…"));
    connect(browse, &QPushButton::clicked, this, [this, edit, title, refreshTls] {
        const QString filter = refreshTls ? QStringLiteral("PEM (*.pem *.crt *.cer *.key);;Все файлы (*)")
                                          : QStringLiteral("PEM (*.pem *.crt *.cer);;Все файлы (*)");
        const QString path = QFileDialog::getOpenFileName(this, title, edit->text(), filter);
        if (!path.isEmpty()) {
            edit->setText(path);
            if (refreshTls)
                refreshTlsInfo();
        }
    });
    layout->addWidget(browse);
    if (refreshTls)
        connect(edit, &QLineEdit::editingFinished, this, &WebServerDialog::refreshTlsInfo);
    return row;
}

QWidget *WebServerDialog::buildTlsTab()
{
    auto *box = new QWidget;
    auto *outer = new QVBoxLayout(box);
    m_tlsForm = new QFormLayout;
    outer->addLayout(m_tlsForm);
    outer->addStretch(1);
    m_tlsMode = new QComboBox;
    m_tlsMode->addItem(QStringLiteral("Выключен (HTTP)"), QStringLiteral("off"));
    m_tlsMode->addItem(QStringLiteral("Выпустить сертификат"), QStringLiteral("generated"));
    m_tlsMode->addItem(QStringLiteral("Свой сертификат"), QStringLiteral("custom"));
    m_tlsMode->setToolTip(QStringLiteral("При включённом HTTPS адреса http:// на этом порту перенаправляются на https://."));
    connect(m_tlsMode, &QComboBox::currentIndexChanged, this, &WebServerDialog::tlsModeChanged);
    m_tlsForm->addRow(QStringLiteral("Режим:"), m_tlsMode);
    m_tlsNames = new QPlainTextEdit;
    m_tlsNames->setMaximumHeight(64);
    m_tlsNames->setToolTip(QStringLiteral("Имена и адреса, по которым браузер открывает сервер. Разделяются пробелом, запятой или новой строкой."));
    m_tlsForm->addRow(QStringLiteral("Имена и адреса:"), m_tlsNames);
    m_tlsGenerate = new QPushButton(QStringLiteral("Выпустить сертификат"));
    connect(m_tlsGenerate, &QPushButton::clicked, this, [this] {
        const bool replace = !m_tlsCertPath.isEmpty();
        if (replace && !m_quiet
            && QMessageBox::question(this, QStringLiteral("Сертификат"),
                                     QStringLiteral("Заменить выпущенный сертификат? Браузерам придётся доверять новому."))
                   != QMessageBox::Yes)
            return;
        generateTls([this](bool ok) {
            if (ok)
                message(false, QStringLiteral("Сертификат"), QStringLiteral("Сертификат выпущен. Сохраните настройки, чтобы применить его."));
        });
    });
    m_tlsForm->addRow(m_tlsGenerate);
    m_tlsCert = new QLineEdit;
    m_tlsCert->setPlaceholderText(QStringLiteral("Сертификат в формате PEM, с цепочкой"));
    m_tlsCertRow = fileRow(m_tlsCert, QStringLiteral("Сертификат"), true);
    m_tlsForm->addRow(QStringLiteral("Сертификат:"), m_tlsCertRow);
    m_tlsKey = new QLineEdit;
    m_tlsKey->setPlaceholderText(QStringLiteral("Ключ в формате PEM, без пароля"));
    m_tlsKeyRow = fileRow(m_tlsKey, QStringLiteral("Закрытый ключ"), true);
    m_tlsForm->addRow(QStringLiteral("Ключ:"), m_tlsKeyRow);
    m_tlsInfo = new QLabel;
    m_tlsInfo->setWordWrap(true);
    m_tlsInfo->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_tlsForm->addRow(m_tlsInfo);
    m_tlsExport = new QPushButton(QStringLiteral("Сохранить сертификат для браузера…"));
    m_tlsExport->setToolTip(QStringLiteral("Сохранить только сертификат, без ключа, чтобы добавить его в доверенные."));
    connect(m_tlsExport, &QPushButton::clicked, this, &WebServerDialog::exportTls);
    m_tlsForm->addRow(m_tlsExport);
    return box;
}

QWidget *WebServerDialog::buildLdapTab()
{
    auto *content = new QWidget;
    auto *outer = new QVBoxLayout(content);
    m_ldapForm = new QFormLayout;
    outer->addLayout(m_ldapForm);
    m_ldapEnabled = new QCheckBox(QStringLiteral("Разрешить вход через LDAP"));
    connect(m_ldapEnabled, &QCheckBox::toggled, this, &WebServerDialog::ldapModeChanged);
    m_ldapForm->addRow(m_ldapEnabled);
    auto *hint = new QLabel(QStringLiteral(
        "Локальные пользователи проверяются первыми: логин, совпавший с локальным, в каталог не отправляется. Владелец "
        "заданий пользователя каталога - логин в нижнем регистре."));
    hint->setWordWrap(true);
    m_ldapForm->addRow(hint);
    m_ldapServers = new QLineEdit;
    m_ldapServers->setPlaceholderText(QStringLiteral("ldaps://dc1.example.org ldaps://dc2.example.org"));
    m_ldapServers->setToolTip(QStringLiteral(
        "Один или несколько адресов через пробел, опрашиваются по порядку. Порт по умолчанию: 389 для ldap://, 636 для ldaps://."));
    m_ldapForm->addRow(QStringLiteral("Серверы:"), m_ldapServers);
    m_ldapStartTls = new QCheckBox(QStringLiteral("StartTLS для адресов ldap://"));
    m_ldapForm->addRow(m_ldapStartTls);
    m_ldapVerify = new QCheckBox(QStringLiteral("Проверять сертификат и имя сервера"));
    connect(m_ldapVerify, &QCheckBox::toggled, this, &WebServerDialog::ldapModeChanged);
    m_ldapForm->addRow(m_ldapVerify);
    m_ldapCa = new QLineEdit;
    m_ldapCa->setPlaceholderText(QStringLiteral("Системное хранилище сертификатов"));
    m_ldapCaRow = fileRow(m_ldapCa, QStringLiteral("Корневой сертификат"), false);
    m_ldapForm->addRow(QStringLiteral("Корневой сертификат:"), m_ldapCaRow);
    m_ldapMode = new QComboBox;
    m_ldapMode->addItem(QStringLiteral("По шаблону логина"), QStringLiteral("direct"));
    m_ldapMode->addItem(QStringLiteral("Поиск служебной учётной записью"), QStringLiteral("search"));
    connect(m_ldapMode, &QComboBox::currentIndexChanged, this, &WebServerDialog::ldapModeChanged);
    m_ldapForm->addRow(QStringLiteral("Учётная запись:"), m_ldapMode);
    m_ldapTemplate = new QLineEdit;
    m_ldapTemplate->setPlaceholderText(QStringLiteral("{username}@example.org"));
    m_ldapTemplate->setToolTip(QStringLiteral(
        "Имя для входа в каталог. {username} заменяется логином. Примеры: {username}@example.org, EXAMPLE\\{username}, "
        "uid={username},ou=people,dc=example,dc=org"));
    m_ldapForm->addRow(QStringLiteral("Шаблон:"), m_ldapTemplate);
    m_ldapBindDn = new QLineEdit;
    m_ldapBindDn->setPlaceholderText(QStringLiteral("Пусто - анонимный поиск"));
    m_ldapForm->addRow(QStringLiteral("Служебная запись:"), m_ldapBindDn);
    m_ldapBindPassword = new QLineEdit;
    m_ldapBindPassword->setEchoMode(QLineEdit::Password);
    m_ldapForm->addRow(QStringLiteral("Пароль служебной записи:"), m_ldapBindPassword);
    m_ldapBaseDn = new QLineEdit;
    m_ldapBaseDn->setPlaceholderText(QStringLiteral("dc=example,dc=org"));
    m_ldapBaseDn->setToolTip(QStringLiteral("Где искать пользователя. Для шаблона нужен только при проверке группы."));
    m_ldapForm->addRow(QStringLiteral("Базовый DN:"), m_ldapBaseDn);
    m_ldapFilter = new QLineEdit;
    m_ldapFilter->setToolTip(QStringLiteral("Active Directory: (sAMAccountName={username}); OpenLDAP: (uid={username})"));
    m_ldapForm->addRow(QStringLiteral("Фильтр пользователя:"), m_ldapFilter);
    m_ldapGroup = new QLineEdit;
    m_ldapGroup->setPlaceholderText(QStringLiteral("Пусто - вход любому пользователю каталога"));
    m_ldapGroup->setToolTip(QStringLiteral("Полный DN группы, например cn=dno,ou=groups,dc=example,dc=org"));
    m_ldapForm->addRow(QStringLiteral("Разрешённая группа:"), m_ldapGroup);
    m_ldapNested = new QCheckBox(QStringLiteral("Учитывать вложенные группы (Active Directory)"));
    m_ldapForm->addRow(m_ldapNested);
    m_ldapTimeout = new QSpinBox;
    m_ldapTimeout->setRange(1, 60);
    m_ldapTimeout->setSuffix(QStringLiteral(" с"));
    m_ldapForm->addRow(QStringLiteral("Таймаут сервера:"), m_ldapTimeout);
    m_ldapCache = new QSpinBox;
    m_ldapCache->setRange(10, 3600);
    m_ldapCache->setSuffix(QStringLiteral(" с"));
    m_ldapCache->setToolTip(QStringLiteral("Сколько действует удачная проверка пароля при повторных входах."));
    m_ldapForm->addRow(QStringLiteral("Запоминать вход:"), m_ldapCache);
    auto *checkBox = new QGroupBox(QStringLiteral("Проверка входа"));
    auto *checkLayout = new QFormLayout(checkBox);
    m_ldapTestUser = new QLineEdit;
    checkLayout->addRow(QStringLiteral("Логин:"), m_ldapTestUser);
    m_ldapTestPassword = new QLineEdit;
    m_ldapTestPassword->setEchoMode(QLineEdit::Password);
    checkLayout->addRow(QStringLiteral("Пароль:"), m_ldapTestPassword);
    m_ldapTest = new QPushButton(QStringLiteral("Проверить"));
    m_ldapTest->setToolTip(QStringLiteral("Проверяет настройки из окна, без сохранения"));
    connect(m_ldapTest, &QPushButton::clicked, this, &WebServerDialog::testLdap);
    checkLayout->addRow(m_ldapTest);
    m_ldapResult = new QLabel;
    m_ldapResult->setWordWrap(true);
    m_ldapResult->setTextInteractionFlags(Qt::TextSelectableByMouse);
    checkLayout->addRow(m_ldapResult);
    outer->addWidget(checkBox);
    outer->addStretch(1);
    auto *scroll = new QScrollArea;
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidget(content);
    m_ldapTab = scroll;
    return scroll;
}

void WebServerDialog::load()
{
    m_connection->get(QStringLiteral("/web"), this, [this](const ApiResult &result) {
        if (!result.ok) {
            m_statusLabel->setText(result.message);
            return;
        }
        applyDocument(result.object());
        m_loaded = true;
        emit loaded();
    });
}

void WebServerDialog::applyDocument(const QJsonObject &document)
{
    const QJsonObject s = document.value(QStringLiteral("settings")).toObject();
    QStringList names;
    for (const QJsonValue &value : s.value(QStringLiteral("tls_names")).toArray())
        names.append(value.toString());
    if (names.isEmpty()) {
        for (const QJsonValue &value : document.value(QStringLiteral("default_names")).toArray())
            names.append(value.toString());
    }
    m_tlsNames->setPlainText(names.join(QLatin1Char('\n')));
    m_tlsCert->setText(s.value(QStringLiteral("tls_cert_path")).toString());
    m_tlsKey->setText(s.value(QStringLiteral("tls_key_path")).toString());
    {
        const QSignalBlocker blocker(m_tlsMode);
        m_tlsMode->setCurrentIndex(std::max(0, m_tlsMode->findData(s.value(QStringLiteral("tls_mode")).toString())));
    }
    tlsModeChanged();
    m_enabled->setChecked(s.value(QStringLiteral("enabled")).toBool());
    m_host->setText(s.value(QStringLiteral("host")).toString(QStringLiteral("0.0.0.0")));
    m_port->setValue(s.value(QStringLiteral("port")).toInt(8765));
    m_publicUrl->setText(s.value(QStringLiteral("public_url")).toString());
    const int ttl = s.value(QStringLiteral("job_ttl_minutes")).toInt(30);
    int best = 0;
    for (int i = 0; i < m_ttlSteps.size(); ++i) {
        if (std::abs(m_ttlSteps.at(i) - ttl) < std::abs(m_ttlSteps.at(best) - ttl))
            best = i;
    }
    m_ttlSlider->setValue(best);
    m_ttlLabel->setText(m_ttlLabels.value(best));
    m_users->setRowCount(0);
    for (const QJsonValue &value : s.value(QStringLiteral("users")).toArray())
        addUser(value.toObject().value(QStringLiteral("username")).toString(), value.toObject().value(QStringLiteral("password")).toString());
    const QJsonObject ldap = s.value(QStringLiteral("ldap")).toObject();
    m_ldapEnabled->setChecked(ldap.value(QStringLiteral("enabled")).toBool());
    m_ldapServers->setText(ldap.value(QStringLiteral("servers")).toString());
    m_ldapStartTls->setChecked(ldap.value(QStringLiteral("start_tls")).toBool());
    m_ldapVerify->setChecked(ldap.value(QStringLiteral("verify_cert")).toBool(true));
    m_ldapCa->setText(ldap.value(QStringLiteral("ca_file")).toString());
    m_ldapMode->setCurrentIndex(std::max(0, m_ldapMode->findData(ldap.value(QStringLiteral("bind_mode")).toString())));
    m_ldapTemplate->setText(ldap.value(QStringLiteral("user_template")).toString());
    m_ldapBindDn->setText(ldap.value(QStringLiteral("bind_dn")).toString());
    m_ldapBindPassword->setText(ldap.value(QStringLiteral("bind_password")).toString());
    m_ldapBaseDn->setText(ldap.value(QStringLiteral("base_dn")).toString());
    m_ldapFilter->setText(ldap.value(QStringLiteral("user_filter")).toString(QStringLiteral("(sAMAccountName={username})")));
    m_ldapGroup->setText(ldap.value(QStringLiteral("required_group")).toString());
    m_ldapNested->setChecked(ldap.value(QStringLiteral("nested_groups")).toBool());
    m_ldapTimeout->setValue(ldap.value(QStringLiteral("timeout_sec")).toInt(5));
    m_ldapCache->setValue(ldap.value(QStringLiteral("cache_ttl_sec")).toInt(300));
    ldapModeChanged();
    updateStatus(document.value(QStringLiteral("status")).toObject());
}

void WebServerDialog::addUser(const QString &username, const QString &password)
{
    const int row = m_users->rowCount();
    m_users->insertRow(row);
    auto *passwordItem = new QTableWidgetItem(password);
    passwordItem->setData(PasswordRole, password);
    m_users->setItem(row, 0, new QTableWidgetItem(username));
    m_users->setItem(row, 1, passwordItem);
}

QJsonArray WebServerDialog::collectUsers() const
{
    QJsonArray users;
    for (int row = 0; row < m_users->rowCount(); ++row) {
        const QTableWidgetItem *name = m_users->item(row, 0);
        const QTableWidgetItem *password = m_users->item(row, 1);
        const QString username = name ? name->text().trimmed() : QString();
        if (username.isEmpty())
            continue;
        users.append(QJsonObject{{QStringLiteral("username"), username},
                                 {QStringLiteral("password"), password ? password->data(PasswordRole).toString() : QString()}});
    }
    return users;
}

QJsonObject WebServerDialog::collectLdap() const
{
    return QJsonObject{
        {QStringLiteral("enabled"), m_ldapEnabled->isChecked()},
        {QStringLiteral("servers"), m_ldapServers->text().trimmed()},
        {QStringLiteral("start_tls"), m_ldapStartTls->isChecked()},
        {QStringLiteral("verify_cert"), m_ldapVerify->isChecked()},
        {QStringLiteral("ca_file"), m_ldapCa->text().trimmed()},
        {QStringLiteral("bind_mode"), m_ldapMode->currentData().toString()},
        {QStringLiteral("user_template"), m_ldapTemplate->text().trimmed()},
        {QStringLiteral("bind_dn"), m_ldapBindDn->text().trimmed()},
        {QStringLiteral("bind_password"), m_ldapBindPassword->text()},
        {QStringLiteral("base_dn"), m_ldapBaseDn->text().trimmed()},
        {QStringLiteral("user_filter"), m_ldapFilter->text().trimmed()},
        {QStringLiteral("required_group"), m_ldapGroup->text().trimmed()},
        {QStringLiteral("nested_groups"), m_ldapNested->isChecked()},
        {QStringLiteral("timeout_sec"), m_ldapTimeout->value()},
        {QStringLiteral("cache_ttl_sec"), m_ldapCache->value()},
    };
}

QJsonObject WebServerDialog::collectSettings() const
{
    const QString host = m_host->text().trimmed();
    return QJsonObject{
        {QStringLiteral("enabled"), m_enabled->isChecked()},
        {QStringLiteral("host"), host.isEmpty() ? QStringLiteral("0.0.0.0") : host},
        {QStringLiteral("port"), m_port->value()},
        {QStringLiteral("public_url"), m_publicUrl->text().trimmed()},
        {QStringLiteral("tls_mode"), m_tlsMode->currentData().toString()},
        {QStringLiteral("tls_cert_path"), m_tlsCert->text().trimmed()},
        {QStringLiteral("tls_key_path"), m_tlsKey->text().trimmed()},
        {QStringLiteral("tls_names"), QJsonArray::fromStringList(splitNames(m_tlsNames->toPlainText()))},
        {QStringLiteral("job_ttl_minutes"), m_ttlSteps.value(m_ttlSlider->value())},
        {QStringLiteral("users"), collectUsers()},
        {QStringLiteral("ldap"), collectLdap()},
    };
}

bool WebServerDialog::hasAccounts() const
{
    for (const QJsonValue &value : collectUsers()) {
        if (!value.toObject().value(QStringLiteral("password")).toString().isEmpty())
            return true;
    }
    return m_ldapEnabled->isChecked();
}

void WebServerDialog::tlsModeChanged()
{
    const QString mode = m_tlsMode->currentData().toString();
    const bool generated = mode == QLatin1String("generated");
    const bool custom = mode == QLatin1String("custom");
    m_tlsForm->setRowVisible(m_tlsNames, generated);
    m_tlsForm->setRowVisible(m_tlsGenerate, generated);
    m_tlsForm->setRowVisible(m_tlsCertRow, custom);
    m_tlsForm->setRowVisible(m_tlsKeyRow, custom);
    m_tlsForm->setRowVisible(m_tlsInfo, mode != QLatin1String("off"));
    m_tlsForm->setRowVisible(m_tlsExport, mode != QLatin1String("off"));
    refreshTlsInfo();
}

void WebServerDialog::ldapModeChanged()
{
    const bool search = m_ldapMode->currentData().toString() == QLatin1String("search");
    m_ldapForm->setRowVisible(m_ldapTemplate, !search);
    m_ldapForm->setRowVisible(m_ldapBindDn, search);
    m_ldapForm->setRowVisible(m_ldapBindPassword, search);
    m_ldapForm->setRowVisible(m_ldapCaRow, m_ldapVerify->isChecked());
}

void WebServerDialog::refreshTlsInfo()
{
    const QString mode = m_tlsMode->currentData().toString();
    m_tlsCertPath.clear();
    if (mode == QLatin1String("off")) {
        m_tlsExport->setEnabled(false);
        return;
    }
    m_connection->request("POST", QStringLiteral("/web/tls/inspect"),
                          QJsonObject{{QStringLiteral("mode"), mode}, {QStringLiteral("cert_path"), m_tlsCert->text().trimmed()},
                                      {QStringLiteral("key_path"), m_tlsKey->text().trimmed()}},
                          {}, this, [this, mode](const ApiResult &result) {
                              if (mode != m_tlsMode->currentData().toString())
                                  return;
                              const QJsonObject info = result.object();
                              if (!result.ok || !info.value(QStringLiteral("ok")).toBool()) {
                                  m_tlsInfo->setText(result.ok ? info.value(QStringLiteral("message")).toString() : result.message);
                                  m_tlsExport->setEnabled(false);
                                  return;
                              }
                              const QString expires = QDateTime::fromSecsSinceEpoch(qint64(info.value(QStringLiteral("not_after")).toDouble()))
                                                          .toString(QStringLiteral("dd.MM.yyyy HH:mm"));
                              const QString state = info.value(QStringLiteral("expired")).toBool()
                                                        ? QStringLiteral("Истёк или ещё не действует: %1").arg(expires)
                                                        : QStringLiteral("Действует до %1").arg(expires);
                              QStringList names;
                              for (const QJsonValue &name : info.value(QStringLiteral("names")).toArray())
                                  names.append(name.toString());
                              m_tlsInfo->setText(QStringLiteral("%1\nИмена: %2\nSHA-256: %3")
                                                     .arg(state,
                                                          names.isEmpty() ? QStringLiteral("имена не указаны в сертификате")
                                                                          : names.join(QStringLiteral(", ")),
                                                          info.value(QStringLiteral("fingerprint")).toString()));
                              m_tlsCertPath = info.value(QStringLiteral("cert_path")).toString();
                              m_tlsExport->setEnabled(true);
                          });
}

void WebServerDialog::generateTls(std::function<void(bool)> done)
{
    m_connection->request("POST", QStringLiteral("/web/tls/generate"),
                          QJsonObject{{QStringLiteral("names"), m_tlsNames->toPlainText()}}, {}, this,
                          [this, done](const ApiResult &result) {
                              if (!result.ok) {
                                  message(true, QStringLiteral("Сертификат"), result.message);
                                  done(false);
                                  return;
                              }
                              refreshTlsInfo();
                              done(true);
                          });
}

void WebServerDialog::exportTls()
{
    if (m_tlsCertPath.isEmpty())
        return;
    const QString path = QFileDialog::getSaveFileName(this, QStringLiteral("Сохранить сертификат"), QStringLiteral("dno-tool.crt"),
                                                      QStringLiteral("Сертификат (*.crt *.pem)"));
    if (path.isEmpty())
        return;
    QFile::remove(path);
    if (!QFile::copy(m_tlsCertPath, path))
        message(true, QStringLiteral("Сертификат"), QStringLiteral("Не удалось сохранить файл."));
}

void WebServerDialog::testLdap()
{
    const QString username = m_ldapTestUser->text().trimmed();
    const QString password = m_ldapTestPassword->text();
    if (username.isEmpty() || password.isEmpty()) {
        m_ldapResult->setText(QStringLiteral("Введите логин и пароль."));
        return;
    }
    m_ldapTest->setEnabled(false);
    m_ldapResult->setStyleSheet(QString());
    m_ldapResult->setText(QStringLiteral("Проверка…"));
    m_connection->request("POST", QStringLiteral("/web/ldap/check"),
                          QJsonObject{{QStringLiteral("ldap"), collectLdap()}, {QStringLiteral("username"), username},
                                      {QStringLiteral("password"), password}},
                          {}, this, [this](const ApiResult &result) {
                              m_ldapTest->setEnabled(true);
                              const bool ok = result.ok && result.object().value(QStringLiteral("ok")).toBool();
                              m_ldapResult->setStyleSheet(ok ? QStringLiteral("color: #27ae60;") : QStringLiteral("color: #c0392b;"));
                              m_ldapResult->setText(result.ok ? result.object().value(QStringLiteral("message")).toString() : result.message);
                          },
                          60'000);
}

void WebServerDialog::validateTls(std::function<void(bool)> done)
{
    // С настройками, при которых сервер не запустится, сохранение не выполняется.
    const QString mode = m_tlsMode->currentData().toString();
    if (mode == QLatin1String("off")) {
        done(true);
        return;
    }
    auto inspect = [this, mode, done] {
        m_connection->request("POST", QStringLiteral("/web/tls/inspect"),
                              QJsonObject{{QStringLiteral("mode"), mode}, {QStringLiteral("cert_path"), m_tlsCert->text().trimmed()},
                                          {QStringLiteral("key_path"), m_tlsKey->text().trimmed()}},
                              {}, this, [this, done](const ApiResult &result) {
                                  const QJsonObject info = result.object();
                                  if (!result.ok || !info.value(QStringLiteral("ok")).toBool()) {
                                      m_tabs->setCurrentIndex(1);
                                      message(true, QStringLiteral("HTTPS"),
                                              result.ok ? info.value(QStringLiteral("message")).toString() : result.message);
                                      done(false);
                                      return;
                                  }
                                  if (info.value(QStringLiteral("expired")).toBool())
                                      message(false, QStringLiteral("HTTPS"),
                                              QStringLiteral("Сертификат истёк или ещё не действует. Браузеры будут показывать предупреждение."));
                                  done(true);
                              });
    };
    if (mode == QLatin1String("generated") && m_tlsCertPath.isEmpty()) {
        generateTls([inspect, done](bool ok) {
            if (ok)
                inspect();
            else
                done(false);
        });
        return;
    }
    inspect();
}

void WebServerDialog::saveSettings(std::function<void(bool)> done)
{
    m_connection->request("PUT", QStringLiteral("/web/settings"), collectSettings(), {}, this,
                          [this, done](const ApiResult &result) {
                              if (!result.ok) {
                                  if (result.message.startsWith(QLatin1String("LDAP")))
                                      m_tabs->setCurrentWidget(m_ldapTab);
                                  message(true, QStringLiteral("Веб-сервер"), result.message);
                                  done(false);
                                  return;
                              }
                              updateStatus(result.object().value(QStringLiteral("status")).toObject());
                              done(true);
                          });
}

void WebServerDialog::save()
{
    if (m_busy)
        return;
    validateTls([this](bool tlsOk) {
        if (!tlsOk)
            return;
        saveSettings([this](bool ok) {
            if (!ok)
                return;
            // Запущенный сервер применяет новые настройки перезапуском.
            if (m_running) {
                if (!hasAccounts()) {
                    message(false, QStringLiteral("Веб-сервер"),
                            QStringLiteral("Нет пользователей и выключен вход через LDAP - сервер будет остановлен."));
                    runServer(QStringLiteral("stop"), QStringLiteral("Настройки сохранены."));
                } else {
                    runServer(QStringLiteral("restart"), QStringLiteral("Настройки сохранены."));
                }
                return;
            }
            message(false, QStringLiteral("Сохранение"), QStringLiteral("Настройки сохранены."));
            emit operationFinished(true, QString());
        });
    });
}

void WebServerDialog::toggleServer()
{
    if (m_busy)
        return;
    if (m_running) {
        runServer(QStringLiteral("stop"), QString());
        return;
    }
    if (!hasAccounts()) {
        message(true, QStringLiteral("Веб-сервер"),
                QStringLiteral("Невозможно запустить сервер: список пользователей пуст.\n"
                               "Добавьте пользователя в таблице или включите вход через LDAP."));
        return;
    }
    // Перед запуском применяются текущие настройки окна.
    validateTls([this](bool tlsOk) {
        if (!tlsOk)
            return;
        saveSettings([this](bool ok) {
            if (ok)
                runServer(QStringLiteral("start"), QString());
        });
    });
}

void WebServerDialog::runServer(const QString &action, const QString &successMessage)
{
    static const QHash<QString, QString> titles = {{QStringLiteral("start"), QStringLiteral("Запуск…")},
                                                   {QStringLiteral("stop"), QStringLiteral("Остановка…")},
                                                   {QStringLiteral("restart"), QStringLiteral("Перезапуск…")}};
    setBusy(true, titles.value(action));
    m_connection->request("POST", QStringLiteral("/web/%1").arg(action), QJsonValue(), {}, this,
                          [this, successMessage](const ApiResult &result) {
                              setBusy(false);
                              const QJsonObject status = result.object().value(QStringLiteral("status")).toObject();
                              if (result.ok)
                                  updateStatus(status);
                              const bool ok = result.ok && result.object().value(QStringLiteral("ok")).toBool();
                              QString error = result.ok ? status.value(QStringLiteral("error")).toString() : result.message;
                              if (!ok && error.isEmpty())
                                  error = QStringLiteral("Не удалось запустить сервер.");
                              if (!ok)
                                  message(true, QStringLiteral("Веб-сервер"), error);
                              else if (!successMessage.isEmpty())
                                  message(false, QStringLiteral("Сохранение"), successMessage);
                              emit operationFinished(ok, ok ? QString() : error);
                          },
                          60'000);
}

void WebServerDialog::setBusy(bool busy, const QString &text)
{
    m_busy = busy;
    m_toggleButton->setEnabled(!busy);
    m_saveButton->setEnabled(!busy);
    if (busy) {
        m_openButton->setEnabled(false);
        m_statusLabel->setText(text);
    }
}

void WebServerDialog::updateStatus(const QJsonObject &status)
{
    m_running = status.value(QStringLiteral("running")).toBool();
    m_url = status.value(QStringLiteral("url")).toString();
    m_suggestedPort = m_running ? 0 : status.value(QStringLiteral("suggested_port")).toInt();
    const bool conflict = !m_running && status.value(QStringLiteral("conflict")).isObject();
    m_conflictLabel->setText(conflict ? status.value(QStringLiteral("error")).toString() : QString());
    m_conflictLabel->setVisible(conflict);
    m_usePortButton->setText(QStringLiteral("Использовать порт %1").arg(m_suggestedPort));
    m_usePortButton->setVisible(conflict && m_suggestedPort > 0);
    if (m_busy)
        return;
    if (!m_running) {
        m_statusLabel->setText(QStringLiteral("Остановлен"));
        m_statusLabel->setStyleSheet(QStringLiteral("font-weight: bold; color: #c0392b;"));
        m_toggleButton->setText(QStringLiteral("Запустить"));
        m_openButton->setEnabled(false);
    } else {
        m_statusLabel->setText(QStringLiteral("Запущен - %1/").arg(m_url));
        m_statusLabel->setStyleSheet(QStringLiteral("font-weight: bold; color: #27ae60;"));
        m_toggleButton->setText(QStringLiteral("Остановить"));
        m_openButton->setEnabled(true);
    }
}

void WebServerDialog::useSuggestedPort()
{
    // Порт меняет человек: свободный порт подставляется, настройки сохраняются, сервер запускается.
    if (m_suggestedPort <= 0 || m_busy)
        return;
    m_port->setValue(m_suggestedPort);
    toggleServer();
}

void WebServerDialog::handleEvent(const QString &type, const QJsonObject &data)
{
    if (type == QLatin1String("web.state"))
        updateStatus(data);
}

void WebServerDialog::message(bool error, const QString &title, const QString &text)
{
    if (m_quiet || text.isEmpty())
        return;
    if (error)
        QMessageBox::critical(this, title, text);
    else
        QMessageBox::information(this, title, text);
}

} // namespace dno
