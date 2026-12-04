#include "ui/settings/nodesettings.h"

#include "core/coreconnection.h"
#include "ui/common/machinelock.h"
#include "ui/common/centeredcheck.h"
#include "ui/common/hintlabel.h"

#include <QAbstractItemView>
#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QCryptographicHash>
#include <QDateTime>
#include <QFile>
#include <QFileDialog>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QJsonArray>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QPointer>
#include <QPushButton>
#include <QRegularExpression>
#include <QSpinBox>
#include <QTableWidget>
#include <QVBoxLayout>

#include <memory>

namespace dno {

namespace {

// Файл служебного ключа - одна короткая строка.
constexpr qint64 MasterFileLimit = 4096;
constexpr int DefaultNodePort = 8801;
enum Column { NameColumn = 0, HostColumn, PortColumn, FingerprintColumn, VisibleColumn, StatusColumn };

QString title()
{
    return QStringLiteral("Ноды");
}

} // namespace

QString NodeSettingsDialog::accessKeyFingerprint(const QString &text, QString *error)
{
    // Ключ доступа - base64url (без выравнивания) открытого ключа TLS ноды (32 байта) и секрета (32 байта).
    QString body = text;
    body.remove(QRegularExpression(QStringLiteral("\\s")));
    const auto decoded = QByteArray::fromBase64Encoding(
        body.toLatin1(), QByteArray::Base64UrlEncoding | QByteArray::AbortOnBase64DecodingErrors);
    if (decoded.decodingStatus != QByteArray::Base64DecodingStatus::Ok || decoded.decoded.size() != 64) {
        if (error)
            *error = QStringLiteral("Ключ доступа не распознан");
        return {};
    }
    const QByteArray digest = QCryptographicHash::hash(decoded.decoded.left(32), QCryptographicHash::Sha256).left(8);
    QStringList parts;
    for (const char byte : digest)
        parts << QStringLiteral("%1").arg(quint8(byte), 2, 16, QLatin1Char('0'));
    return parts.join(QLatin1Char(':'));
}

QString NodeSettingsDialog::diagnosticText(const QJsonObject &state)
{
    // Сведения о последнем обмене без токенов и содержимого запросов.
    const double success = state.value(QStringLiteral("last_success")).toDouble();
    const QString last = success > 0
                             ? QDateTime::fromMSecsSinceEpoch(qint64(success * 1000)).toString(QStringLiteral("dd.MM HH:mm:ss"))
                             : QStringLiteral("нет");
    const QString error = state.value(QStringLiteral("error")).toString();
    return QStringLiteral("Последний успешный обмен: %1\nЭтап: %2\nВерсия: %3\nОшибка API: %4")
        .arg(last, state.value(QStringLiteral("stage")).toString(QStringLiteral("не подключалась")),
             state.value(QStringLiteral("version")).toString(QStringLiteral("неизвестна")),
             error.isEmpty() ? QStringLiteral("нет") : error);
}

NodeSettingsDialog::NodeSettingsDialog(CoreConnection *connection, QWidget *parent)
    : QDialog(parent), m_connection(connection)
{
    setSizeGripEnabled(true);
    setWindowTitle(QStringLiteral("Ноды (федерация)"));
    setMinimumWidth(760);
    setMinimumHeight(520);
    buildUi();
    load();
    // Ноды ведёт служба: пользователь без прав администратора видит их, но не меняет.
    if (connection && !connection->canManageMachine()) {
        setWindowTitle(windowTitle() + QStringLiteral(" (только просмотр)"));
        auto lock = [this] { lockForViewing(this, {m_closeButton}); };
        connect(this, &NodeSettingsDialog::loaded, this, lock);
        lock();
    }
}

void NodeSettingsDialog::buildUi()
{
    auto *layout = new QVBoxLayout(this);

    auto *hint = new HintLabel(QStringLiteral(
        "Ноды - другие копии программы, объединённые в единую сеть: "
        "хосты каждой ноды видны в общем дереве, со статусами, "
        "миниатюрами и возможностью выполнять команды. Чтобы подключить "
        "ноду, получите у её оператора ключ доступа и укажите адрес и порт; "
        "свой ключ передавать не нужно. Владелец ключа доступа получает "
        "полное управление нодой; новый ключ отзывает доступ у всех. "
        "Node API использует HTTPS с проверкой ключа."));
    layout->addWidget(hint);

    m_banLabel = new QLabel(QStringLiteral(
        "Эта копия программы заблокирована после очистки ноды: выполнение "
        "команд и подключение к нодам запрещены. Блокировка снимается только "
        "служебным ключом."));
    m_banLabel->setWordWrap(true);
    m_banLabel->setStyleSheet(QStringLiteral("color: white; background-color: #b00020; padding: 4px;"));
    m_banLabel->setVisible(false);
    layout->addWidget(m_banLabel);

    // Эта нода.
    layout->addWidget(new QLabel(QStringLiteral("<b>Эта нода</b>")));
    auto *ownRow = new QHBoxLayout;
    ownRow->addWidget(new QLabel(QStringLiteral("Ключ доступа:")));
    m_accessKey = new QLineEdit;
    m_accessKey->setReadOnly(true);
    m_accessKey->setEchoMode(QLineEdit::Password);
    m_accessKey->setPlaceholderText(QStringLiteral("<ключ отсутствует>"));
    m_accessKey->setToolTip(QStringLiteral("Передайте ключ операторам, которым нужен доступ к этой ноде. "
                                           "Кто знает ключ, тот управляет нодой."));
    ownRow->addWidget(m_accessKey, 1);
    m_showKeyButton = new QPushButton(QStringLiteral("Показать"));
    m_showKeyButton->setCheckable(true);
    connect(m_showKeyButton, &QPushButton::toggled, this, &NodeSettingsDialog::toggleKey);
    ownRow->addWidget(m_showKeyButton);
    m_copyButton = new QPushButton(QStringLiteral("Копировать"));
    connect(m_copyButton, &QPushButton::clicked, this, &NodeSettingsDialog::copyAccessKey);
    ownRow->addWidget(m_copyButton);
    layout->addLayout(ownRow);

    auto *ownRow2 = new QHBoxLayout;
    ownRow2->addWidget(new QLabel(QStringLiteral("Отпечаток ключа:")));
    m_fingerprint = new QLabel;
    m_fingerprint->setTextInteractionFlags(Qt::TextSelectableByMouse);
    ownRow2->addWidget(m_fingerprint, 1);
    ownRow2->addWidget(new QLabel(QStringLiteral("Порт прослушивания:")));
    m_port = new QSpinBox;
    m_port->setRange(1, 65535);
    m_port->setValue(DefaultNodePort);
    ownRow2->addWidget(m_port);
    m_listen = new QCheckBox(QStringLiteral("Принимать подключения других нод"));
    ownRow2->addWidget(m_listen);
    layout->addLayout(ownRow2);

    auto *ownRow3 = new QHBoxLayout;
    m_regenButton = new QPushButton(QStringLiteral("Новый ключ доступа…"));
    m_regenButton->setToolTip(QStringLiteral("Создать новый ключ доступа: все, кому был передан старый, "
                                             "потеряют доступ к этой ноде"));
    connect(m_regenButton, &QPushButton::clicked, this, &NodeSettingsDialog::regenerateKey);
    m_applyListenButton = new QPushButton(QStringLiteral("Применить настройки сервера"));
    connect(m_applyListenButton, &QPushButton::clicked, this, &NodeSettingsDialog::applyListen);
    ownRow3->addStretch(1);
    ownRow3->addWidget(m_applyListenButton);
    ownRow3->addWidget(m_regenButton);
    layout->addLayout(ownRow3);
    // Порт занят другим сервером (служба, программа другого пользователя): причина и свободный порт.
    auto *conflictRow = new QHBoxLayout;
    m_serverError = new QLabel;
    m_serverError->setWordWrap(true);
    m_serverError->setStyleSheet(QStringLiteral("color: #c0392b;"));
    m_usePortButton = new QPushButton;
    connect(m_usePortButton, &QPushButton::clicked, this, &NodeSettingsDialog::useSuggestedPort);
    conflictRow->addWidget(m_serverError, 1);
    conflictRow->addWidget(m_usePortButton);
    layout->addLayout(conflictRow);
    m_serverError->hide();
    m_usePortButton->hide();
    connect(m_connection, &CoreConnection::eventReceived, this, [this](const QJsonObject &event) {
        if (event.value(QStringLiteral("type")).toString() == QLatin1String("nodes.server"))
            showServerState(event.value(QStringLiteral("data")).toObject());
    });

    // Таблица нод.
    layout->addWidget(new QLabel(QStringLiteral("<b>Подключённые ноды</b>")));
    m_table = new QTableWidget(0, 6);
    m_table->setHorizontalHeaderLabels({QStringLiteral("Имя"), QStringLiteral("Хост"), QStringLiteral("Порт"),
                                        QStringLiteral("Отпечаток ключа"), QStringLiteral("Отображение"),
                                        QStringLiteral("Статус")});
    m_table->horizontalHeader()->setSectionResizeMode(NameColumn, QHeaderView::Stretch);
    m_table->horizontalHeader()->setSectionResizeMode(HostColumn, QHeaderView::Stretch);
    m_table->horizontalHeader()->setSectionResizeMode(FingerprintColumn, QHeaderView::Stretch);
    m_table->horizontalHeader()->setSectionResizeMode(StatusColumn, QHeaderView::ResizeToContents);
    m_table->setItemDelegateForColumn(VisibleColumn, new CenteredCheckDelegate(m_table));
    m_table->verticalHeader()->setVisible(false);
    m_table->setSelectionBehavior(QAbstractItemView::SelectRows);
    layout->addWidget(m_table, 1);

    auto *buttons = new QHBoxLayout;
    m_addButton = new QPushButton(QStringLiteral("Добавить…"));
    connect(m_addButton, &QPushButton::clicked, this, &NodeSettingsDialog::showAddDialog);
    m_deleteButton = new QPushButton(QStringLiteral("Удалить"));
    connect(m_deleteButton, &QPushButton::clicked, this, &NodeSettingsDialog::deleteNodes);
    m_changeKeyButton = new QPushButton(QStringLiteral("Сменить ключ…"));
    m_changeKeyButton->setToolTip(QStringLiteral("Указать новый ключ доступа выбранной ноды (после его смены на ноде)"));
    connect(m_changeKeyButton, &QPushButton::clicked, this, &NodeSettingsDialog::changeKey);
    m_checkButton = new QPushButton(QStringLiteral("Проверить связь"));
    m_checkButton->setToolTip(QStringLiteral("Проверить связь с выбранными нодами (или со всеми, "
                                             "если ничего не выделено) и показать результат"));
    connect(m_checkButton, &QPushButton::clicked, this, &NodeSettingsDialog::checkNodes);
    m_checkStatus = new QLabel;
    buttons->addWidget(m_checkButton);
    buttons->addWidget(m_checkStatus, 1);
    buttons->addStretch(0);
    buttons->addWidget(m_addButton);
    buttons->addWidget(m_changeKeyButton);
    buttons->addWidget(m_deleteButton);
    // Служебное меню скрыто, пока не нажато Ctrl+Alt+Shift.
    m_serviceButton = new QPushButton(QStringLiteral("Служебное"));
    m_serviceButton->setStyleSheet(QStringLiteral("color: white; background-color: #b00020;"));
    auto *serviceMenu = new QMenu(m_serviceButton);
    connect(serviceMenu, &QMenu::aboutToShow, this, [this, serviceMenu] { fillServiceMenu(serviceMenu); });
    m_serviceButton->setMenu(serviceMenu);
    m_serviceButton->setVisible(false);
    buttons->addWidget(m_serviceButton);
    layout->addLayout(buttons);

    auto *bottom = new QHBoxLayout;
    m_saveButton = new QPushButton(QStringLiteral("Сохранить"));
    connect(m_saveButton, &QPushButton::clicked, this, &NodeSettingsDialog::save);
    m_closeButton = new QPushButton(QStringLiteral("Закрыть"));
    connect(m_closeButton, &QPushButton::clicked, this, &QDialog::accept);
    bottom->addStretch(1);
    bottom->addWidget(m_saveButton);
    bottom->addWidget(m_closeButton);
    layout->addLayout(bottom);
}

// --- Загрузка --------------------------------------------------------------------------------

void NodeSettingsDialog::load()
{
    m_connection->get(QStringLiteral("/nodes"), this, [this](const ApiResult &result) {
        if (!result.ok) {
            m_checkStatus->setText(result.message);
            return;
        }
        const QJsonObject document = result.object();
        applyDocument(document);
        m_table->setRowCount(0);
        for (const QJsonValue &value : document.value(QStringLiteral("nodes")).toArray())
            addRow(value.toObject());
        m_connection->get(QStringLiteral("/nodes/access-key"), this, [this](const ApiResult &key) {
            if (key.ok) {
                m_accessKey->setText(key.object().value(QStringLiteral("access_key")).toString());
                m_fingerprint->setText(key.object().value(QStringLiteral("fingerprint")).toString());
            } else {
                m_accessKey->clear();
                m_fingerprint->setText(key.message);
            }
            m_loaded = true;
            emit loaded();
        });
    });
}

void NodeSettingsDialog::applyDocument(const QJsonObject &document)
{
    const QJsonObject settings = document.value(QStringLiteral("settings")).toObject();
    m_port->setValue(settings.value(QStringLiteral("listen_port")).toInt(DefaultNodePort));
    m_listen->setChecked(settings.value(QStringLiteral("listen_enabled")).toBool());
    const QJsonObject master = document.value(QStringLiteral("master")).toObject();
    m_masterSupported = master.value(QStringLiteral("supported")).toBool();
    m_masterLoaded = master.value(QStringLiteral("loaded")).toBool();
    m_banned = document.value(QStringLiteral("banned")).toBool();
    m_banLabel->setVisible(m_banned);
    showServerState(document.value(QStringLiteral("server")).toObject());
}

void NodeSettingsDialog::showServerState(const QJsonObject &server)
{
    const bool running = server.value(QStringLiteral("running")).toBool();
    const bool conflict = !running && server.value(QStringLiteral("conflict")).isObject();
    m_suggestedPort = conflict ? server.value(QStringLiteral("suggested_port")).toInt() : 0;
    m_serverError->setText(conflict ? server.value(QStringLiteral("error")).toString() : QString());
    m_serverError->setVisible(conflict);
    m_usePortButton->setText(QStringLiteral("Использовать порт %1").arg(m_suggestedPort));
    m_usePortButton->setVisible(m_suggestedPort > 0);
}

void NodeSettingsDialog::useSuggestedPort()
{
    // Порт меняет человек: свободный порт подставляется, приём включается, сервер перезапускается.
    if (m_suggestedPort <= 0 || m_serverPending)
        return;
    m_port->setValue(m_suggestedPort);
    m_listen->setChecked(true);
    applyListen();
}

void NodeSettingsDialog::refreshState()
{
    // Служебный ключ и блокировка после действий служебного меню.
    m_connection->get(QStringLiteral("/nodes"), this, [this](const ApiResult &result) {
        if (!result.ok)
            return;
        const QJsonObject document = result.object();
        const QJsonObject master = document.value(QStringLiteral("master")).toObject();
        m_masterSupported = master.value(QStringLiteral("supported")).toBool();
        m_masterLoaded = master.value(QStringLiteral("loaded")).toBool();
        m_banned = document.value(QStringLiteral("banned")).toBool();
        m_banLabel->setVisible(m_banned);
    });
}

void NodeSettingsDialog::addRow(const QJsonObject &node)
{
    const int row = m_table->rowCount();
    m_table->insertRow(row);
    const QString iid = node.value(QStringLiteral("iid")).toString();
    auto *name = new QTableWidgetItem(node.value(QStringLiteral("name")).toString());
    name->setData(Qt::UserRole, iid);
    auto *host = new QTableWidgetItem(node.value(QStringLiteral("host")).toString());
    auto *port = new QTableWidgetItem(QString::number(node.value(QStringLiteral("port")).toInt(DefaultNodePort)));
    port->setTextAlignment(Qt::AlignCenter);
    auto *fingerprint = new QTableWidgetItem(node.value(QStringLiteral("fingerprint")).toString());
    fingerprint->setFlags(fingerprint->flags() & ~Qt::ItemIsEditable);
    // «Отображение»: секция в дереве и опрос (скрытая из меню дерева нода возвращается галкой).
    auto *visible = new QTableWidgetItem;
    visible->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable | Qt::ItemIsUserCheckable);
    visible->setCheckState(node.value(QStringLiteral("autoconnect")).toBool(true) ? Qt::Checked : Qt::Unchecked);
    visible->setTextAlignment(Qt::AlignCenter);
    visible->setToolTip(QStringLiteral("Показывать ноду у себя: секция в дереве и опрос статусов. "
                                       "Снято: секция скрыта, опрос остановлен, запись и ключ сохраняются. "
                                       "Возвращает ноду, скрытую из контекстного меню дерева."));
    m_table->setItem(row, NameColumn, name);
    m_table->setItem(row, HostColumn, host);
    m_table->setItem(row, PortColumn, port);
    m_table->setItem(row, FingerprintColumn, fingerprint);
    m_table->setItem(row, VisibleColumn, visible);
    const QJsonObject diagnostics = node.value(QStringLiteral("diagnostics")).toObject();
    m_diagnostics.insert(iid, diagnostics);
    auto *status = new QTableWidgetItem(QStringLiteral("-"));
    status->setFlags(status->flags() & ~Qt::ItemIsEditable);
    status->setTextAlignment(Qt::AlignCenter);
    status->setToolTip(diagnosticText(diagnostics));
    m_table->setItem(row, StatusColumn, status);
}

int NodeSettingsDialog::rowOf(const QString &iid) const
{
    for (int row = 0; row < m_table->rowCount(); ++row) {
        if (QTableWidgetItem *item = m_table->item(row, NameColumn); item && item->data(Qt::UserRole).toString() == iid)
            return row;
    }
    return -1;
}

QString NodeSettingsDialog::selectedIid(QString *host) const
{
    // iid и адрес единственной выделенной ноды, иначе пусто.
    const QModelIndexList rows = m_table->selectionModel()->selectedRows();
    if (rows.size() != 1)
        return {};
    const int row = rows.first().row();
    if (host)
        *host = m_table->item(row, HostColumn) ? m_table->item(row, HostColumn)->text().trimmed() : QString();
    return m_table->item(row, NameColumn) ? m_table->item(row, NameColumn)->data(Qt::UserRole).toString() : QString();
}

void NodeSettingsDialog::report(bool ok, const QString &message, bool critical)
{
    if (!m_quiet) {
        if (ok)
            QMessageBox::information(this, title(), message);
        else if (critical)
            QMessageBox::critical(this, title(), message);
        else
            QMessageBox::warning(this, title(), message);
    }
    emit operationFinished(ok, message);
}

// --- Записи нод ------------------------------------------------------------------------------

void NodeSettingsDialog::showAddDialog()
{
    // Строки формы прижаты кверху, свободное место снизу.
    QDialog dialog(this);
    dialog.setWindowTitle(QStringLiteral("Добавить ноду"));
    dialog.setMinimumWidth(600);
    auto *outer = new QVBoxLayout(&dialog);
    auto *form = new QFormLayout;
    form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    outer->addLayout(form);
    auto *nameEdit = new QLineEdit;
    form->addRow(QStringLiteral("Имя ноды:"), nameEdit);
    auto *hostEdit = new QLineEdit;
    hostEdit->setPlaceholderText(QStringLiteral("например, 192.168.1.10"));
    auto *portSpin = new QSpinBox;
    portSpin->setRange(1, 65535);
    portSpin->setValue(DefaultNodePort);
    auto *addressRow = new QHBoxLayout;
    addressRow->addWidget(hostEdit, 1);
    addressRow->addWidget(new QLabel(QStringLiteral("Порт:")));
    addressRow->addWidget(portSpin);
    form->addRow(QStringLiteral("Хост (IP или hostname):"), addressRow);
    auto *keyEdit = new QLineEdit;
    keyEdit->setEchoMode(QLineEdit::Password);
    keyEdit->setPlaceholderText(QStringLiteral("вставьте ключ доступа из настроек той ноды"));
    form->addRow(QStringLiteral("Ключ доступа ноды:"), keyEdit);
    auto *fpHint = new HintLabel;
    form->addRow(QString(), fpHint);
    outer->addStretch(1);
    connect(keyEdit, &QLineEdit::textChanged, fpHint, [fpHint](const QString &raw) {
        const QString text = raw.trimmed();
        if (text.isEmpty()) {
            fpHint->clear();
            return;
        }
        QString error;
        const QString fingerprint = accessKeyFingerprint(text, &error);
        fpHint->setText(fingerprint.isEmpty()
                            ? QStringLiteral("%1. Проверьте вставку").arg(error)
                            : QStringLiteral("Отпечаток ключа: %1. Сверьте его с оператором ноды").arg(fingerprint));
    });
    auto *buttons = new QHBoxLayout;
    auto *ok = new QPushButton(QStringLiteral("Добавить"));
    auto *cancel = new QPushButton(QStringLiteral("Отмена"));
    buttons->addStretch(1);
    buttons->addWidget(ok);
    buttons->addWidget(cancel);
    outer->addLayout(buttons);
    connect(ok, &QPushButton::clicked, &dialog, &QDialog::accept);
    connect(cancel, &QPushButton::clicked, &dialog, &QDialog::reject);
    if (dialog.exec() != QDialog::Accepted)
        return;
    addNode(nameEdit->text(), hostEdit->text(), portSpin->value(), keyEdit->text());
}

void NodeSettingsDialog::addNode(const QString &name, const QString &host, int port, const QString &accessKey)
{
    const QString address = host.trimmed();
    const QString caption = name.trimmed().isEmpty() ? address : name.trimmed();
    const QString key = accessKey.trimmed();
    if (address.isEmpty()) {
        report(false, QStringLiteral("Укажите хост ноды."));
        return;
    }
    if (key.isEmpty() && m_masterLoaded) {
        startMasterProbe(caption, address, port);
        return;
    }
    if (key.isEmpty()) {
        report(false, QStringLiteral("Укажите ключ доступа ноды."));
        return;
    }
    createNode(QJsonObject{{QStringLiteral("name"), caption}, {QStringLiteral("host"), address},
                           {QStringLiteral("port"), port}, {QStringLiteral("access_key"), key}});
}

void NodeSettingsDialog::createNode(const QJsonObject &body)
{
    m_connection->request(QByteArrayLiteral("POST"), QStringLiteral("/nodes"), body, {}, this, [this](const ApiResult &result) {
        const QJsonObject data = result.object();
        if (!result.ok || !data.value(QStringLiteral("ok")).toBool()) {
            report(false, result.ok ? data.value(QStringLiteral("message")).toString() : result.message);
            return;
        }
        addRow(data.value(QStringLiteral("node")).toObject());
        saveSilent([this](bool) { emit operationFinished(true, QString()); });
    });
}

void NodeSettingsDialog::startMasterProbe(const QString &name, const QString &host, int port)
{
    // Нода без ключа доступа: первое подключение служебным ключом закрепляет её ключ TLS.
    if (m_probeBusy || host.isEmpty())
        return;
    m_probeBusy = true;
    m_addButton->setEnabled(false);
    m_checkStatus->setText(QStringLiteral("Подключение к %1 …").arg(host));
    m_connection->request(QByteArrayLiteral("POST"), QStringLiteral("/nodes/probe-master"),
                          QJsonObject{{QStringLiteral("host"), host}, {QStringLiteral("port"), port}}, {}, this,
                          [this, name, host, port](const ApiResult &result) {
                              m_probeBusy = false;
                              m_addButton->setEnabled(true);
                              const QJsonObject data = result.object();
                              const QString message = result.ok ? data.value(QStringLiteral("message")).toString() : result.message;
                              m_checkStatus->setText(message);
                              if (!result.ok || !data.value(QStringLiteral("ok")).toBool()) {
                                  report(false, QStringLiteral("Нода не добавлена: %1").arg(message));
                                  return;
                              }
                              createNode(QJsonObject{{QStringLiteral("name"), name}, {QStringLiteral("host"), host},
                                                     {QStringLiteral("port"), port},
                                                     {QStringLiteral("pubkey"), data.value(QStringLiteral("pubkey")).toString()}});
                          });
}

void NodeSettingsDialog::changeKey()
{
    if (m_table->selectionModel()->selectedRows().size() != 1) {
        report(true, QStringLiteral("Выберите ровно одну ноду."));
        return;
    }
    const QString iid = selectedIid();
    if (iid.isEmpty())
        return;
    bool ok = false;
    const QString text = QInputDialog::getText(this, QStringLiteral("Ключ доступа"), QStringLiteral("Новый ключ доступа ноды:"),
                                               QLineEdit::Password, QString(), &ok);
    if (!ok || text.trimmed().isEmpty())
        return;
    m_connection->request(QByteArrayLiteral("PUT"), QStringLiteral("/nodes/%1").arg(iid),
                          QJsonObject{{QStringLiteral("access_key"), text.trimmed()}}, {}, this,
                          [this, iid](const ApiResult &result) {
                              const QJsonObject data = result.object();
                              const QString message = result.ok ? data.value(QStringLiteral("message")).toString() : result.message;
                              if (!result.ok || !data.value(QStringLiteral("ok")).toBool()) {
                                  report(false, message);
                                  return;
                              }
                              m_checkStatus->setText(message);
                              // Новый отпечаток - из записи ноды в ядре.
                              m_connection->get(QStringLiteral("/nodes"), this, [this, iid](const ApiResult &nodes) {
                                  for (const QJsonValue &value : nodes.object().value(QStringLiteral("nodes")).toArray()) {
                                      const QJsonObject node = value.toObject();
                                      const int row = rowOf(iid);
                                      if (node.value(QStringLiteral("iid")).toString() == iid && row >= 0)
                                          m_table->item(row, FingerprintColumn)->setText(node.value(QStringLiteral("fingerprint")).toString());
                                  }
                                  emit operationFinished(true, QString());
                              });
                          });
}

void NodeSettingsDialog::deleteNodes()
{
    const QModelIndexList rows = m_table->selectionModel()->selectedRows();
    if (rows.isEmpty())
        return;
    if (!m_quiet
        && QMessageBox::question(this, QStringLiteral("Удаление ноды"),
                                 QStringLiteral("Удалить %1 ноду(ы)? Клиент будет остановлен, секция "
                                                "исчезнет из дерева.")
                                     .arg(rows.size()),
                                 QMessageBox::Yes | QMessageBox::No, QMessageBox::No)
               != QMessageBox::Yes)
        return;
    for (const QModelIndex &index : rows) {
        QTableWidgetItem *item = m_table->item(index.row(), NameColumn);
        const QString iid = item ? item->data(Qt::UserRole).toString() : QString();
        if (iid.isEmpty())
            continue;
        m_connection->request(QByteArrayLiteral("DELETE"), QStringLiteral("/nodes/%1").arg(iid), {}, {}, this,
                              [this, iid](const ApiResult &result) {
                                  if (!result.ok) {
                                      report(false, result.message);
                                      return;
                                  }
                                  if (const int row = rowOf(iid); row >= 0)
                                      m_table->removeRow(row);
                                  emit operationFinished(true, QString());
                              });
    }
}

// --- Проверка связи --------------------------------------------------------------------------

void NodeSettingsDialog::checkNodes()
{
    // Рукопожатие с выделенными нодами (или со всеми) по одной; итог - колонка «Статус».
    if (!m_checkQueue.isEmpty())
        return;
    QList<int> rows;
    for (const QModelIndex &index : m_table->selectionModel()->selectedRows())
        rows.append(index.row());
    if (rows.isEmpty())
        for (int row = 0; row < m_table->rowCount(); ++row)
            rows.append(row);
    QStringList hosts;
    for (int row : rows) {
        QTableWidgetItem *item = m_table->item(row, NameColumn);
        const QString iid = item ? item->data(Qt::UserRole).toString() : QString();
        if (iid.isEmpty())
            continue;
        m_checkQueue.append(iid);
        hosts.append(m_table->item(row, HostColumn) ? m_table->item(row, HostColumn)->text() : QString());
    }
    if (m_checkQueue.isEmpty()) {
        m_checkStatus->setText(QStringLiteral("Нет нод для проверки"));
        return;
    }
    m_checkButton->setEnabled(false);
    m_checkStatus->setText(QStringLiteral("Проверка: %1 …").arg(hosts.join(QStringLiteral(", "))));
    checkNext();
}

void NodeSettingsDialog::checkNext()
{
    if (m_checkQueue.isEmpty()) {
        m_checkButton->setEnabled(true);
        emit operationFinished(true, m_checkStatus->text());
        return;
    }
    const QString iid = m_checkQueue.first();
    m_connection->request(QByteArrayLiteral("POST"), QStringLiteral("/nodes/%1/check").arg(iid), QJsonObject(), {}, this,
                          [this, iid](const ApiResult &result) {
                              m_checkQueue.removeAll(iid);
                              const QJsonObject data = result.object();
                              const bool ok = result.ok && data.value(QStringLiteral("ok")).toBool();
                              const QString message = result.ok ? data.value(QStringLiteral("message")).toString() : result.message;
                              if (data.contains(QStringLiteral("diagnostics")))
                                  m_diagnostics.insert(iid, data.value(QStringLiteral("diagnostics")).toObject());
                              if (const int row = rowOf(iid); row >= 0) {
                                  QTableWidgetItem *status = m_table->item(row, StatusColumn);
                                  status->setText(ok ? QStringLiteral("✓ Доступна") : QStringLiteral("! Ошибка"));
                                  status->setForeground(ok ? Qt::darkGreen : Qt::darkRed);
                                  status->setToolTip(message + QLatin1Char('\n') + diagnosticText(m_diagnostics.value(iid)));
                                  const QString host = m_table->item(row, HostColumn) ? m_table->item(row, HostColumn)->text() : iid;
                                  m_table->item(row, NameColumn)->setToolTip(QStringLiteral("%1: %2").arg(host, message));
                              }
                              m_checkStatus->setText(message);
                              checkNext();
                          });
}

// --- Служебное меню --------------------------------------------------------------------------

void NodeSettingsDialog::keyPressEvent(QKeyEvent *event)
{
    const Qt::KeyboardModifiers needed = Qt::ControlModifier | Qt::AltModifier | Qt::ShiftModifier;
    if ((event->modifiers() & needed) == needed)
        m_serviceButton->setVisible(true);
    QDialog::keyPressEvent(event);
}

void NodeSettingsDialog::fillServiceMenu(QMenu *menu)
{
    // Пункты по текущему состоянию; сам ключ не показывается.
    menu->clear();
    const bool selected = !selectedIid().isEmpty();
    QAction *wipe = menu->addAction(QStringLiteral("Очистить ноду…"), this, [this] { remoteAction(QStringLiteral("wipe")); });
    QAction *block = menu->addAction(QStringLiteral("Заблокировать ноду…"), this, [this] { remoteAction(QStringLiteral("block")); });
    wipe->setEnabled(selected);
    block->setEnabled(selected);
    if (!m_masterSupported)
        return;
    QAction *unblock = menu->addAction(QStringLiteral("Разблокировать ноду…"), this, [this] { remoteAction(QStringLiteral("unblock")); });
    unblock->setEnabled(selected);
    unblock->setToolTip(QStringLiteral("Требуется служебный ключ"));
    menu->addSeparator();
    if (m_masterLoaded)
        menu->addAction(QStringLiteral("Забыть служебный ключ"), this, &NodeSettingsDialog::removeMasterKey);
    else
        menu->addAction(QStringLiteral("Загрузить служебный ключ…"), this, &NodeSettingsDialog::importMasterKey);
    if (m_banned)
        menu->addAction(QStringLiteral("Снять блокировку этой копии…"), this, &NodeSettingsDialog::liftBan);
}

bool NodeSettingsDialog::confirmWipe(const QString &host)
{
    // Подтверждение очистки вводом адреса ноды.
    QDialog dialog(this);
    dialog.setWindowTitle(QStringLiteral("Очистка ноды"));
    auto *layout = new QVBoxLayout(&dialog);
    auto *warning = new QLabel(QStringLiteral("На ноде <b>%1</b> будут НЕОБРАТИМО удалены все ключи, "
                                              "настройки, хосты, команды и учётные данные, а также весь каталог "
                                              "~/.ssh (включая authorized_keys), программа на ней завершится. "
                                              "Копия программы на ноде будет заблокирована, пока блокировка не "
                                              "снята служебным ключом.")
                                   .arg(host.toHtmlEscaped()));
    warning->setWordWrap(true);
    warning->setFixedWidth(420);
    layout->addWidget(warning);
    layout->addWidget(new QLabel(QStringLiteral("Для подтверждения введите адрес ноды <b>%1</b>:").arg(host.toHtmlEscaped())));
    auto *field = new QLineEdit;
    field->setPlaceholderText(host);
    layout->addWidget(field);
    auto *buttons = new QHBoxLayout;
    auto *ok = new QPushButton(QStringLiteral("Очистить"));
    ok->setEnabled(false);
    ok->setStyleSheet(QStringLiteral("color: white; background-color: #b00020;"));
    auto *cancel = new QPushButton(QStringLiteral("Отмена"));
    buttons->addStretch(1);
    buttons->addWidget(ok);
    buttons->addWidget(cancel);
    layout->addLayout(buttons);
    connect(field, &QLineEdit::textChanged, ok, [ok, host](const QString &text) { ok->setEnabled(text.trimmed() == host); });
    connect(ok, &QPushButton::clicked, &dialog, &QDialog::accept);
    connect(cancel, &QPushButton::clicked, &dialog, &QDialog::reject);
    return dialog.exec() == QDialog::Accepted;
}

void NodeSettingsDialog::remoteAction(const QString &action)
{
    // Очистить, заблокировать или разблокировать выбранную ноду.
    if (m_remoteBusy)
        return;
    QString host;
    const QString iid = selectedIid(&host);
    if (iid.isEmpty()) {
        report(true, QStringLiteral("Выберите ровно одну ноду."));
        return;
    }
    QString status;
    if (action == QLatin1String("wipe")) {
        if (!confirmWipe(host))
            return;
        status = QStringLiteral("Очистка ноды %1 …").arg(host);
    } else if (action == QLatin1String("block")) {
        if (QMessageBox::question(this, QStringLiteral("Блокировка ноды"),
                                  QStringLiteral("Заблокировать ноду %1? Данные сохранятся, но выполнять "
                                                 "команды и подключаться к нодам она не сможет, пока "
                                                 "блокировка не снята служебным ключом.")
                                      .arg(host),
                                  QMessageBox::Yes | QMessageBox::No, QMessageBox::No)
            != QMessageBox::Yes)
            return;
        status = QStringLiteral("Блокировка ноды %1 …").arg(host);
    } else {
        if (!m_masterLoaded) {
            report(false, QStringLiteral("Снять блокировку можно только служебным ключом. Сначала загрузите его."));
            return;
        }
        if (QMessageBox::question(this, QStringLiteral("Разблокировка ноды"), QStringLiteral("Снять блокировку с ноды %1?").arg(host),
                                  QMessageBox::Yes | QMessageBox::No, QMessageBox::No)
            != QMessageBox::Yes)
            return;
        status = QStringLiteral("Разблокировка ноды %1 …").arg(host);
    }
    m_remoteBusy = true;
    m_serviceButton->setEnabled(false);
    m_checkStatus->setText(status);
    m_connection->request(QByteArrayLiteral("POST"), QStringLiteral("/nodes/%1/%2").arg(iid, action), QJsonObject(), {}, this,
                          [this](const ApiResult &result) {
                              m_remoteBusy = false;
                              m_serviceButton->setEnabled(true);
                              const QJsonObject data = result.object();
                              const bool ok = result.ok && data.value(QStringLiteral("ok")).toBool();
                              const QString message = result.ok ? data.value(QStringLiteral("message")).toString() : result.message;
                              m_checkStatus->setText(message);
                              report(ok, ok ? message : QStringLiteral("Не выполнено: %1").arg(message));
                          });
}

QString NodeSettingsDialog::promptMasterKey()
{
    // Служебный ключ вставкой в поле или из файла; пусто - отмена или файл не прочитан.
    QDialog dialog(this);
    dialog.setWindowTitle(QStringLiteral("Служебный ключ"));
    auto *layout = new QVBoxLayout(&dialog);
    layout->addWidget(new QLabel(QStringLiteral("Вставьте служебный ключ или выберите файл:")));
    auto *field = new QLineEdit;
    field->setEchoMode(QLineEdit::Password);
    layout->addWidget(field);
    auto *buttons = new QHBoxLayout;
    auto *fromFile = new QPushButton(QStringLiteral("Из файла…"));
    connect(fromFile, &QPushButton::clicked, &dialog, [&dialog, field] {
        const QString path = QFileDialog::getOpenFileName(&dialog, QStringLiteral("Служебный ключ"));
        if (path.isEmpty())
            return;
        QFile file(path);
        const QByteArray data = file.open(QIODevice::ReadOnly) ? file.read(MasterFileLimit) : QByteArray();
        bool ascii = file.error() == QFileDevice::NoError && !data.isNull();
        for (const char ch : data)
            ascii = ascii && uchar(ch) < 0x80;
        if (!ascii) {
            QMessageBox::warning(&dialog, title(), QStringLiteral("Не удалось прочитать файл."));
            return;
        }
        field->setText(QString::fromLatin1(data).trimmed());
    });
    auto *ok = new QPushButton(QStringLiteral("OK"));
    connect(ok, &QPushButton::clicked, &dialog, &QDialog::accept);
    auto *cancel = new QPushButton(QStringLiteral("Отмена"));
    connect(cancel, &QPushButton::clicked, &dialog, &QDialog::reject);
    buttons->addWidget(fromFile);
    buttons->addStretch(1);
    buttons->addWidget(ok);
    buttons->addWidget(cancel);
    layout->addLayout(buttons);
    if (dialog.exec() != QDialog::Accepted)
        return {};
    return field->text().trimmed();
}

void NodeSettingsDialog::importMasterKey()
{
    const QString text = promptMasterKey();
    if (text.isEmpty())
        return;
    m_connection->request(QByteArrayLiteral("POST"), QStringLiteral("/nodes/master-key"),
                          QJsonObject{{QStringLiteral("text"), text}}, {}, this, [this](const ApiResult &result) {
                              const QJsonObject data = result.object();
                              report(result.ok && data.value(QStringLiteral("ok")).toBool(),
                                     result.ok ? data.value(QStringLiteral("message")).toString() : result.message);
                              refreshState();
                          });
}

void NodeSettingsDialog::removeMasterKey()
{
    if (QMessageBox::question(this, QStringLiteral("Служебный ключ"),
                              QStringLiteral("Забыть загруженный служебный ключ? Ноды, добавленные без "
                                             "ключа доступа, перестанут подключаться до новой загрузки."),
                              QMessageBox::Yes | QMessageBox::No, QMessageBox::No)
        != QMessageBox::Yes)
        return;
    m_connection->request(QByteArrayLiteral("DELETE"), QStringLiteral("/nodes/master-key"), {}, {}, this,
                          [this](const ApiResult &) { refreshState(); });
}

void NodeSettingsDialog::liftBan()
{
    // Загруженным служебным ключом или ключом из окна ввода.
    const QString text = m_masterLoaded ? QString() : promptMasterKey();
    if (text.isEmpty() && !m_masterLoaded)
        return;
    m_connection->request(QByteArrayLiteral("POST"), QStringLiteral("/nodes/ban/lift"), QJsonObject{{QStringLiteral("text"), text}},
                          {}, this, [this](const ApiResult &result) {
                              const QJsonObject data = result.object();
                              refreshState();
                              report(result.ok && data.value(QStringLiteral("ok")).toBool(),
                                     result.ok ? data.value(QStringLiteral("message")).toString() : result.message);
                          });
}

// --- Эта нода --------------------------------------------------------------------------------

void NodeSettingsDialog::toggleKey(bool shown)
{
    m_accessKey->setEchoMode(shown ? QLineEdit::Normal : QLineEdit::Password);
    m_showKeyButton->setText(shown ? QStringLiteral("Скрыть") : QStringLiteral("Показать"));
}

void NodeSettingsDialog::copyAccessKey()
{
    const QString text = m_accessKey->text();
    if (!text.isEmpty()) {
        QApplication::clipboard()->setText(text);
        m_copyButton->setText(QStringLiteral("Скопировано ✓"));
    } else {
        m_copyButton->setText(QStringLiteral("Ключ отсутствует"));
    }
}

void NodeSettingsDialog::regenerateKey()
{
    if (QMessageBox::question(this, QStringLiteral("Новый ключ доступа"),
                              QStringLiteral("Создать новый ключ доступа к этой ноде?\n\n"
                                             "Все, кому был передан текущий ключ, сразу потеряют доступ. "
                                             "Новый ключ нужно передать тем, кому доступ по-прежнему нужен."),
                              QMessageBox::Yes | QMessageBox::No, QMessageBox::No)
        != QMessageBox::Yes)
        return;
    m_connection->request(QByteArrayLiteral("POST"), QStringLiteral("/nodes/access-key/regenerate"), QJsonObject(), {}, this,
                          [this](const ApiResult &result) {
                              if (!result.ok) {
                                  report(false, QStringLiteral("Не удалось сохранить новый ключ доступа."));
                                  return;
                              }
                              m_accessKey->setText(result.object().value(QStringLiteral("access_key")).toString());
                              m_fingerprint->setText(result.object().value(QStringLiteral("fingerprint")).toString());
                              m_copyButton->setText(QStringLiteral("Копировать"));
                              report(true, QStringLiteral("Новый ключ доступа создан. Прежний ключ больше не действует."));
                          });
}

void NodeSettingsDialog::applyListen()
{
    // Порт и приём подключений сохраняются, сервер ноды перезапускается (снятая галка - останавливается).
    if (m_serverPending)
        return;
    const bool enabled = m_listen->isChecked();
    m_serverPending = true;
    m_applyListenButton->setEnabled(false);
    m_connection->request(QByteArrayLiteral("PUT"), QStringLiteral("/nodes/settings"),
                          QJsonObject{{QStringLiteral("listen_port"), m_port->value()},
                                      {QStringLiteral("listen_enabled"), enabled},
                                      {QStringLiteral("restart"), true}},
                          {}, this, [this, enabled](const ApiResult &result) {
                              m_serverPending = false;
                              m_applyListenButton->setEnabled(true);
                              if (!result.ok) {
                                  report(false, result.message);
                                  return;
                              }
                              const QJsonObject server = result.object().value(QStringLiteral("server")).toObject();
                              showServerState(server);
                              const bool running = server.value(QStringLiteral("running")).toBool();
                              if (running != enabled) {
                                  const QString error = server.value(QStringLiteral("error")).toString();
                                  report(false, error.isEmpty() ? QStringLiteral("Не удалось применить настройки сервера нод.") : error);
                                  return;
                              }
                              report(true, QStringLiteral("Настройки сервера применены."));
                          });
}

// --- Сохранение ------------------------------------------------------------------------------

void NodeSettingsDialog::saveSilent(const std::function<void(bool)> &done)
{
    // Имя, адрес, порт и отображение каждой строки - в записи нод ядра.
    QList<QPair<QString, QJsonObject>> changes;
    for (int row = 0; row < m_table->rowCount(); ++row) {
        QTableWidgetItem *item = m_table->item(row, NameColumn);
        const QString iid = item ? item->data(Qt::UserRole).toString() : QString();
        if (iid.isEmpty())
            continue;
        bool portOk = true;
        const int port = m_table->item(row, PortColumn) ? m_table->item(row, PortColumn)->text().toInt(&portOk) : DefaultNodePort;
        if (!portOk) {
            done(false);
            return;
        }
        QTableWidgetItem *visible = m_table->item(row, VisibleColumn);
        changes.append({iid, QJsonObject{{QStringLiteral("name"), item->text().trimmed()},
                                         {QStringLiteral("host"), m_table->item(row, HostColumn)
                                                                      ? m_table->item(row, HostColumn)->text().trimmed()
                                                                      : QString()},
                                         {QStringLiteral("port"), port},
                                         {QStringLiteral("autoconnect"), visible ? visible->checkState() == Qt::Checked : true}}});
    }
    if (changes.isEmpty()) {
        done(true);
        return;
    }
    auto pending = std::make_shared<int>(int(changes.size()));
    auto allOk = std::make_shared<bool>(true);
    for (const auto &[iid, body] : changes) {
        m_connection->request(QByteArrayLiteral("PUT"), QStringLiteral("/nodes/%1").arg(iid), body, {}, this,
                              [pending, allOk, done](const ApiResult &result) {
                                  *allOk = *allOk && result.ok && result.object().value(QStringLiteral("ok")).toBool();
                                  if (--*pending == 0)
                                      done(*allOk);
                              });
    }
}

void NodeSettingsDialog::save()
{
    saveSilent([this](bool ok) {
        if (ok)
            report(true, QStringLiteral("Настройки нод сохранены."));
        else
            report(false, QStringLiteral("Не удалось сохранить часть нод."), true);
    });
}

} // namespace dno
