#include "ui/hosts/sshkeysdialog.h"

#include "core/coreconnection.h"
#include "protocol/paths.h"
#include "ui/common/hintlabel.h"
#include "ui/common/viewstate.h"
#include "ui/common/icons.h"

#include <QClipboard>
#include <QCryptographicHash>
#include <QFile>
#include <QGuiApplication>
#include <QBuffer>
#include <QSaveFile>
#include <QtCore/private/qzipreader_p.h>
#include <QtCore/private/qzipwriter_p.h>

#include <QComboBox>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QBrush>
#include <QColor>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPointer>
#include <QPushButton>
#include <QSet>
#include <QTableWidget>
#include <QUrl>
#include <QVBoxLayout>

#include <functional>
#include <memory>
#include <optional>

namespace dno {

namespace {

// Тип ключа по имени файла (id_ed25519, id_rsa, id_ecdsa и их варианты «имя.суффикс»).
QString keyTypeForName(const QString &name)
{
    static const QList<QPair<QString, QString>> types{{QStringLiteral("id_ed25519"), QStringLiteral("ssh-ed25519")},
                                                     {QStringLiteral("id_rsa"), QStringLiteral("ssh-rsa")},
                                                     {QStringLiteral("id_ecdsa"), QStringLiteral("ecdsa-sha2-nistp256")}};
    for (const auto &[prefix, type] : types)
        if (name == prefix || name.startsWith(prefix + QLatin1Char('.')))
            return type;
    return {};
}

// Отпечаток открытого ключа как у ssh-keygen -l: SHA256:<base64 без =>.
QString publicFingerprint(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    const QList<QByteArray> parts = file.readAll().simplified().split(' ');
    if (parts.size() < 2)
        return {};
    const QByteArray blob = QByteArray::fromBase64(parts.at(1));
    QByteArray digest = QCryptographicHash::hash(blob, QCryptographicHash::Sha256).toBase64();
    while (digest.endsWith('='))
        digest.chop(1);
    return QStringLiteral("SHA256:") + QString::fromLatin1(digest);
}

bool writeKeyFile(const QString &path, const QByteArray &data, bool privateKey, QString *error)
{
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        *error = file.errorString();
        return false;
    }
    // Права ставятся на временный файл до переименования: ключ не появляется на месте с правами по umask.
    file.setPermissions(privateKey ? (QFile::ReadOwner | QFile::WriteOwner)
                                   : (QFile::ReadOwner | QFile::WriteOwner | QFile::ReadGroup | QFile::ReadOther));
    file.write(data);
    if (!file.commit()) {
        *error = file.errorString();
        return false;
    }
    return true;
}

QString encoded(const QString &name)
{
    return QString::fromLatin1(QUrl::toPercentEncoding(name));
}

const char excludedKeysView[] = "ssh_keys";

QStringList excludedKeys()
{
    return ViewState().get(QLatin1String(excludedKeysView), QStringLiteral("excluded")).toStringList();
}

void setKeyExcluded(const QString &fingerprint, bool excluded)
{
    if (fingerprint.isEmpty())
        return;
    QStringList list = excludedKeys();
    list.removeAll(fingerprint);
    if (excluded)
        list.append(fingerprint);
    ViewState().set(QLatin1String(excludedKeysView), QStringLiteral("excluded"), list);
}

// Закрытые ключи каталога в порядке выбора ключа по умолчанию: первый в пустом хранилище им и становится.
QStringList privateKeyNames(const QString &dir)
{
    QStringList names;
    for (const QString &name : QDir(dir).entryList(QDir::Files, QDir::Name))
        if (!name.endsWith(QLatin1String(".pub")) && !keyTypeForName(name).isEmpty())
            names.append(name);
    int front = 0;
    for (const char *preferred : {"id_ed25519", "id_rsa", "id_ecdsa"}) {
        const int index = names.indexOf(QLatin1String(preferred));
        if (index >= 0)
            names.move(index, front++);
    }
    return names;
}

QString userKnownHostsPath()
{
    return paths::userSshDir() + QStringLiteral("/known_hosts");
}

// Запись known_hosts из строки файла; комментарии, пометки @... и неполные строки - nullopt.
std::optional<QJsonObject> knownHostEntry(const QByteArray &line)
{
    const QByteArray text = line.simplified();
    if (text.isEmpty() || text.startsWith('#') || text.startsWith('@'))
        return std::nullopt;
    const QList<QByteArray> parts = text.split(' ');
    if (parts.size() < 3)
        return std::nullopt;
    return QJsonObject{{QStringLiteral("host"), QString::fromUtf8(parts.at(0))},
                       {QStringLiteral("type"), QString::fromUtf8(parts.at(1))},
                       {QStringLiteral("key"), QString::fromUtf8(parts.at(2))}};
}

// Записи known_hosts пользователя; файла нет - пусто, файл не читается - nullopt.
std::optional<QJsonArray> userKnownHosts()
{
    QFile file(userKnownHostsPath());
    if (!file.exists())
        return QJsonArray{};
    if (!file.open(QIODevice::ReadOnly))
        return std::nullopt;
    QJsonArray entries;
    while (!file.atEnd())
        if (const auto entry = knownHostEntry(file.readLine()))
            entries.append(*entry);
    return entries;
}

// Оставить в файле пользователя только записи kept; прочие строки (комментарии, @cert-authority) не меняются.
bool keepUserKnownHosts(QJsonArray kept, QString *error)
{
    QFile source(userKnownHostsPath());
    if (!source.exists())
        return true;
    if (!source.open(QIODevice::ReadOnly)) {
        *error = source.errorString();
        return false;
    }
    QByteArray data;
    while (!source.atEnd()) {
        const QByteArray line = source.readLine();
        if (const auto entry = knownHostEntry(line)) {
            int index = 0;
            while (index < kept.size() && kept.at(index).toObject() != *entry)
                ++index;
            if (index == kept.size())
                continue;
            kept.removeAt(index);
        }
        data += line;
    }
    source.close();
    QSaveFile file(userKnownHostsPath());
    if (!file.open(QIODevice::WriteOnly) || file.write(data) != data.size() || !file.commit()) {
        *error = file.errorString();
        return false;
    }
    return true;
}

struct KeySync
{
    CoreConnection *connection = nullptr;
    QStringList pending;  // ещё не проверенные файлы
    QSet<QString> fingerprints;
    QSet<QString> names;  // имена, занятые в хранилище
};

constexpr char keySyncRunning[] = "dnoKeySync";

// По одному ключу: следующий после ответа ядра. Нечитаемый ключ и ключ с паролем пропускаются.
void syncNextKey(const std::shared_ptr<KeySync> &state)
{
    CoreConnection *connection = state->connection;
    while (!state->pending.isEmpty()) {
        const QString name = state->pending.takeFirst();
        const QString path = paths::userSshDir() + QLatin1Char('/') + name;
        const QString known = publicFingerprint(path + QStringLiteral(".pub"));
        if (!known.isEmpty() && (state->fingerprints.contains(known) || excludedKeys().contains(known)))
            continue;
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly))
            continue;
        const QString text = QString::fromUtf8(file.readAll());
        connection->request(QByteArrayLiteral("POST"), QStringLiteral("/ssh/key-info"),
                            QJsonObject{{QStringLiteral("private"), text}}, {}, connection,
                            [state, name, text](const ApiResult &info) {
                                const QString fingerprint = info.object().value(QStringLiteral("fingerprint")).toString();
                                if (!info.ok || fingerprint.isEmpty() || state->fingerprints.contains(fingerprint)
                                    || excludedKeys().contains(fingerprint)) {
                                    syncNextKey(state);
                                    return;
                                }
                                state->fingerprints.insert(fingerprint);
                                QJsonObject body{{QStringLiteral("private"), text}};
                                if (!state->names.contains(name))
                                    body.insert(QStringLiteral("name"), name);
                                state->connection->request(QByteArrayLiteral("POST"), QStringLiteral("/ssh/keys/content"), body, {},
                                                           state->connection, [state](const ApiResult &) { syncNextKey(state); });
                            });
        return;
    }
    connection->setProperty(keySyncRunning, false);
}

} // namespace

void syncUserKeys(CoreConnection *connection)
{
    if (connection->property(keySyncRunning).toBool())
        return;
    connection->setProperty(keySyncRunning, true);
    connection->get(QStringLiteral("/ssh/keys"), connection, [connection](const ApiResult &result) {
        if (!result.ok || !result.object().value(QStringLiteral("core_store")).toBool()) {
            connection->setProperty(keySyncRunning, false);
            return;
        }
        auto state = std::make_shared<KeySync>();
        state->connection = connection;
        state->pending = privateKeyNames(paths::userSshDir());
        for (const QJsonValue &value : result.object().value(QStringLiteral("keys")).toArray()) {
            state->fingerprints.insert(value.toObject().value(QStringLiteral("fingerprint")).toString());
            state->names.insert(value.toObject().value(QStringLiteral("name")).toString());
        }
        syncNextKey(state);
    });
}

SshKeysWidget::SshKeysWidget(CoreConnection *connection, QWidget *parent) : QWidget(parent), m_connection(connection)
{
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);

    m_source = new HintLabel;
    m_source->setVisible(false);
    layout->addWidget(m_source);

    m_table = new QTableWidget(0, 6);
    m_table->setHorizontalHeaderLabels({QStringLiteral("Имя"), QStringLiteral("Тип"), QStringLiteral("Закрытый"),
                                        QStringLiteral("Открытый"), QStringLiteral("По умолчанию"),
                                        QStringLiteral("Доступно ядру")});
    m_table->setColumnHidden(5, true);
    m_table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    for (int col = 1; col < 6; ++col)
        m_table->horizontalHeader()->setSectionResizeMode(col, QHeaderView::ResizeToContents);
    m_table->verticalHeader()->setVisible(false);
    m_table->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_table->setSelectionMode(QAbstractItemView::SingleSelection);
    m_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_table->setIconSize(QSize(16, 16));
    layout->addWidget(m_table, 1);

    auto addButton = [this](const QString &text, const QString &tip = {}) {
        auto *button = new QPushButton(text);
        if (!tip.isEmpty())
            button->setToolTip(tip);
        m_buttons.append(button);
        return button;
    };
    connect(addButton(QStringLiteral("Создать пару")), &QPushButton::clicked, this, &SshKeysWidget::createPair);
    connect(addButton(QStringLiteral("Удалить")), &QPushButton::clicked, this, &SshKeysWidget::deletePair);
    connect(addButton(QStringLiteral("Экспорт")), &QPushButton::clicked, this, &SshKeysWidget::exportPair);
    connect(addButton(QStringLiteral("Импорт")), &QPushButton::clicked, this, [this] {
        const QString path = QFileDialog::getOpenFileName(this, QStringLiteral("Импорт ключа"), importDirectory(),
                                                          QStringLiteral("Все файлы (*)"));
        if (!path.isEmpty())
            importKey(path);
    });
    m_paste = addButton(QStringLiteral("Вставить текст…"),
                        QStringLiteral("Добавить закрытый ключ, вставив его текст (PEM или OpenSSH)"));
    connect(m_paste, &QPushButton::clicked, this, &SshKeysWidget::pasteKey);
    m_copyPublic = addButton(QStringLiteral("Копировать public"),
                             QStringLiteral("Скопировать открытый ключ выбранной строки в буфер обмена, чтобы добавить его на хосты"));
    connect(m_copyPublic, &QPushButton::clicked, this, &SshKeysWidget::copyPublic);
    m_extract = addButton(QStringLiteral("Извлечь public"),
                          QStringLiteral("Извлечь открытый ключ из закрытого для выбранной строки"));
    connect(m_extract, &QPushButton::clicked, this, &SshKeysWidget::extractPublic);
    connect(addButton(QStringLiteral("По умолчанию"), QStringLiteral("Сделать выбранный ключ ключом по умолчанию")),
            &QPushButton::clicked, this, &SshKeysWidget::makeDefault);
    connect(addButton(QStringLiteral("Просмотр known_hosts"), QStringLiteral("Открыть диалог просмотра known_hosts")),
            &QPushButton::clicked, this, &SshKeysWidget::showKnownHosts);
    m_buttonRows = new QVBoxLayout;
    layout->addLayout(m_buttonRows);
    setExtendedActions(false);
    connect(m_table, &QTableWidget::itemChanged, this, [this](QTableWidgetItem *item) {
        if (!m_filling && item->column() == 5)
            setCoreAvailable(item->row(), item->checkState() == Qt::Checked);
    });
    connect(m_table, &QTableWidget::cellDoubleClicked, this, [this](int, int column) {
        if (column != 5)
            makeDefault();
    });
    connect(connection, &CoreConnection::stateChanged, this, [this] {
        if (m_connection->isConnected())
            reload();
    });
    // Набор ключей изменили (это окно, другое окно или другой клиент): список перечитывается.
    connect(connection, &CoreConnection::eventReceived, this, [this](const QJsonObject &event) {
        if (event.value(QStringLiteral("type")).toString() == QLatin1String("core_keys.changed"))
            reload();
    });
    reload();
}

void SshKeysWidget::setExtendedActions(bool extended)
{
    m_extended = extended;
    m_paste->setVisible(extended);
    m_copyPublic->setVisible(extended);
    updateSourceLabel();
    layoutButtons();
}

void SshKeysWidget::layoutButtons()
{
    // Кнопки в один ряд (окно и мастер); с расширенными действиями ряд разбивается надвое, иначе страница
    // окна настроек становится шире экрана. Кнопки остаются дочерними виджетами, меняются только ряды.
    while (QLayoutItem *item = m_buttonRows->takeAt(0)) {
        if (QLayout *rowLayout = item->layout()) {
            while (QLayoutItem *inner = rowLayout->takeAt(0))
                delete inner;
        }
        delete item;
    }
    // Порядок в m_buttons: Создать пару, Удалить, Экспорт, Импорт, Вставить текст, Копировать public,
    // Извлечь public, По умолчанию, Просмотр known_hosts.
    if (!m_extended) {
        auto *row = new QHBoxLayout;
        for (QPushButton *button : std::as_const(m_buttons))
            row->addWidget(button);
        row->addStretch();
        m_buttonRows->addLayout(row);
        return;
    }
    // Расширенный вид (окно «Настройки ядра»): слева правка набора, справа обмен файлами; во второй строке слева
    // сведения о ключе, справа выбор ключа по умолчанию.
    auto *first = new QHBoxLayout;
    for (int i : {0, 1, 4})
        first->addWidget(m_buttons.at(i));
    first->addStretch();
    for (int i : {3, 2})
        first->addWidget(m_buttons.at(i));
    m_buttonRows->addLayout(first);
    auto *second = new QHBoxLayout;
    for (int i : {8, 6, 5})
        second->addWidget(m_buttons.at(i));
    second->addStretch();
    second->addWidget(m_buttons.at(7));
    m_buttonRows->addLayout(second);
}

QString SshKeysWidget::importDirectory() const
{
    // Файлы для импорта пользователь обычно держит в своём ~/.ssh (у ядра службы свой каталог).
    return m_sshDir;
}

void SshKeysWidget::updateSourceLabel()
{
    m_source->setVisible(m_extended);
    m_source->setText(m_coreStore
                          ? QStringLiteral("Ключи из %1 копируются в хранилище ядра сами: ими пользуются служба, веб-сервер "
                                           "и ноды. Снятая галочка «Доступно ядру» убирает ключ из хранилища.")
                                .arg(QDir::toNativeSeparators(m_sshDir))
                          : QStringLiteral("Ключи, которыми ядро подключается к хостам. Это файлы в каталоге %1 "
                                           "(пользовательские данные).")
                                .arg(QDir::toNativeSeparators(m_sshDir)));
}

QString SshKeysWidget::userKeyPath(const QString &name) const
{
    return m_sshDir + QLatin1Char('/') + name;
}

void SshKeysWidget::reload()
{
    m_connection->get(QStringLiteral("/ssh/keys"), this, [this](const ApiResult &result) {
        if (!result.ok)
            return;
        m_coreStore = result.object().value(QStringLiteral("core_store")).toBool();
        const QJsonArray listed = result.object().value(QStringLiteral("keys")).toArray();
        if (!m_coreStore) {
            // Ядро работает с файлами каталога: список ядра и есть список ключей.
            m_sshDir = result.object().value(QStringLiteral("ssh_dir")).toString();
            m_coreKeys = {};
            m_coreDefault.clear();
            m_rows = {};
            for (const QJsonValue &key : listed) {
                QJsonObject row = key.toObject();
                row.insert(QStringLiteral("user"), true);
                row.insert(QStringLiteral("core_name"), QString());
                m_rows.append(row);
            }
        } else {
            // Ядро берёт ключи из своего хранилища: показываются ключи пользователя и ключи ядра.
            m_sshDir = paths::userSshDir();
            m_coreKeys = listed;
            m_coreDefault.clear();
            for (const QJsonValue &key : std::as_const(m_coreKeys))
                if (key.toObject().value(QStringLiteral("is_default")).toBool())
                    m_coreDefault = key.toObject().value(QStringLiteral("name")).toString();
            buildRows();
            resolveFingerprints();
            // Новый файл в ~/.ssh: скопируется и придёт событием core_keys.changed.
            syncUserKeys(m_connection);
        }
        updateSourceLabel();
        fillTable();
    });
}

QJsonArray SshKeysWidget::scanUserKeys() const
{
    QJsonArray keys;
    QStringList names;
    for (const QString &entry : QDir(m_sshDir).entryList(QDir::Files, QDir::Name)) {
        const QString name = entry.endsWith(QLatin1String(".pub")) ? entry.chopped(4) : entry;
        if (names.contains(name) || keyTypeForName(name).isEmpty())
            continue;
        names.append(name);
    }
    for (const QString &name : std::as_const(names)) {
        const bool priv = QFileInfo(userKeyPath(name)).isFile();
        const bool pub = QFileInfo(userKeyPath(name) + QStringLiteral(".pub")).isFile();
#ifndef Q_OS_WIN
        // Закрытый ключ с правами для группы или остальных OpenSSH отвергает: приводим к 0600.
        if (priv) {
            const QFileDevice::Permissions loose = QFileDevice::ReadGroup | QFileDevice::WriteGroup | QFileDevice::ExeGroup
                                                   | QFileDevice::ReadOther | QFileDevice::WriteOther | QFileDevice::ExeOther;
            if (QFile::permissions(userKeyPath(name)) & loose)
                QFile::setPermissions(userKeyPath(name), QFile::ReadOwner | QFile::WriteOwner);
        }
#endif
        QString fingerprint = pub ? publicFingerprint(userKeyPath(name) + QStringLiteral(".pub")) : QString();
        if (fingerprint.isEmpty())
            fingerprint = m_privateFingerprints.value(name);  // из закрытого ключа, когда .pub нет
        keys.append(QJsonObject{{QStringLiteral("name"), name},
                                {QStringLiteral("type"), keyTypeForName(name)},
                                {QStringLiteral("has_priv"), priv},
                                {QStringLiteral("has_pub"), pub},
                                {QStringLiteral("pair_match"), priv && pub},
                                {QStringLiteral("fingerprint"), fingerprint}});
    }
    return keys;
}

QString SshKeysWidget::coreNameFor(const QString &fingerprint) const
{
    if (fingerprint.isEmpty())
        return {};
    for (const QJsonValue &value : std::as_const(m_coreKeys))
        if (value.toObject().value(QStringLiteral("fingerprint")).toString() == fingerprint)
            return value.toObject().value(QStringLiteral("name")).toString();
    return {};
}

void SshKeysWidget::buildRows()
{
    // Строки: файлы ~/.ssh пользователя (ядру доступны, если такой ключ есть в хранилище по отпечатку) и ключи
    // ядра, которых у пользователя нет («только у ядра»).
    m_rows = {};
    QSet<QString> matched;
    for (const QJsonValue &value : scanUserKeys()) {
        QJsonObject row = value.toObject();
        const QString coreName = coreNameFor(row.value(QStringLiteral("fingerprint")).toString());
        if (!coreName.isEmpty())
            matched.insert(coreName);
        row.insert(QStringLiteral("user"), true);
        row.insert(QStringLiteral("core_name"), coreName);
        row.insert(QStringLiteral("is_default"), !coreName.isEmpty() && coreName == m_coreDefault);
        m_rows.append(row);
    }
    for (const QJsonValue &value : std::as_const(m_coreKeys)) {
        QJsonObject row = value.toObject();
        const QString name = row.value(QStringLiteral("name")).toString();
        if (matched.contains(name))
            continue;
        row.insert(QStringLiteral("user"), false);
        row.insert(QStringLiteral("core_name"), name);
        m_rows.append(row);
    }
}

void SshKeysWidget::resolveFingerprints()
{
    // У ключа без .pub отпечаток неизвестен: ядро считает его по закрытому ключу, и строка сопоставляется с ключом ядра.
    for (const QJsonValue &value : std::as_const(m_rows)) {
        const QJsonObject row = value.toObject();
        const QString name = row.value(QStringLiteral("name")).toString();
        if (!row.value(QStringLiteral("user")).toBool() || !row.value(QStringLiteral("has_priv")).toBool()
            || !row.value(QStringLiteral("fingerprint")).toString().isEmpty() || m_privateFingerprints.contains(name))
            continue;
        QFile file(userKeyPath(name));
        if (!file.open(QIODevice::ReadOnly))
            continue;
        m_privateFingerprints.insert(name, QString());  // запрошено, повторно не спрашивать
        ++m_fingerprintsPending;
        m_connection->request(QByteArrayLiteral("POST"), QStringLiteral("/ssh/key-info"),
                              QJsonObject{{QStringLiteral("private"), QString::fromUtf8(file.readAll())}}, {}, this,
                              [this, name](const ApiResult &result) {
                                  --m_fingerprintsPending;
                                  if (result.ok)
                                      m_privateFingerprints.insert(name, result.object().value(QStringLiteral("fingerprint")).toString());
                                  if (m_fingerprintsPending == 0 && m_coreStore) {
                                      buildRows();
                                      fillTable();
                                  }
                              });
    }
}

void SshKeysWidget::fillTable()
{
    const QIcon ok = icons::icon(QStringLiteral("result_success"));
    const QIcon err = icons::icon(QStringLiteral("result_failure"));
    const QBrush muted(HintLabel::hintColor(palette()));
    m_filling = true;
    m_table->setColumnHidden(5, !m_coreStore);
    m_table->setRowCount(0);
    for (const QJsonValue &value : std::as_const(m_rows)) {
        const QJsonObject key = value.toObject();
        const int row = m_table->rowCount();
        m_table->insertRow(row);
        const bool userRow = key.value(QStringLiteral("user")).toBool(true);
        const bool available = !m_coreStore || !key.value(QStringLiteral("core_name")).toString().isEmpty();
        QString name = key.value(QStringLiteral("name")).toString();
        if (!userRow)
            name += QStringLiteral(" (только у ядра)");
        auto *nameItem = new QTableWidgetItem(name);
        const QString fingerprint = key.value(QStringLiteral("fingerprint")).toString();
        if (!fingerprint.isEmpty())
            nameItem->setToolTip(fingerprint);
        m_table->setItem(row, 0, nameItem);
        auto *type = new QTableWidgetItem(key.value(QStringLiteral("type")).toString());
        type->setTextAlignment(Qt::AlignCenter);
        m_table->setItem(row, 1, type);
        const bool priv = key.value(QStringLiteral("has_priv")).toBool();
        const bool pub = key.value(QStringLiteral("has_pub")).toBool();
        const bool match = key.value(QStringLiteral("pair_match")).toBool();
        m_table->setItem(row, 2, new QTableWidgetItem(priv ? ok : err, priv ? QStringLiteral("есть") : QStringLiteral("нет")));
        QTableWidgetItem *pubItem;
        if (pub && priv)
            pubItem = new QTableWidgetItem(match ? ok : err, match ? QStringLiteral("совпадает") : QStringLiteral("НЕ совпадает"));
        else
            pubItem = new QTableWidgetItem(pub ? ok : err, pub ? QStringLiteral("есть") : QStringLiteral("нет"));
        m_table->setItem(row, 3, pubItem);
        auto *defaultItem = new QTableWidgetItem(key.value(QStringLiteral("is_default")).toBool() ? QStringLiteral("✔") : QString());
        defaultItem->setTextAlignment(Qt::AlignCenter);
        m_table->setItem(row, 4, defaultItem);
        // «Доступно ядру»: галочка и текст состояния; недоступный ядру ключ приглушён и подписан.
        auto *coreItem = new QTableWidgetItem(available ? QStringLiteral("Доступен") : QStringLiteral("Не доступен ядру"));
        coreItem->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable | ((priv || !userRow) ? Qt::ItemIsUserCheckable : Qt::NoItemFlags));
        coreItem->setCheckState(available ? Qt::Checked : Qt::Unchecked);
        coreItem->setToolTip(available ? QStringLiteral("Ключ есть в хранилище ядра: им пользуются служба, веб-сервер и ноды.\n"
                                                        "Снимите галочку, чтобы убрать его из хранилища ядра.")
                                       : QStringLiteral("Ядро этот ключ не видит и не может им подключаться к хостам.\n"
                                                        "Поставьте галочку, чтобы скопировать его в хранилище ядра."));
        if (!available)
            coreItem->setForeground(QBrush(QColor(QStringLiteral("#d18c28"))));
        m_table->setItem(row, 5, coreItem);
        if (m_coreStore && !available) {
            for (int col = 0; col < 5; ++col)
                if (QTableWidgetItem *item = m_table->item(row, col))
                    item->setForeground(muted);
        }
    }
    m_filling = false;
    // Фокус ставит текущей первую ячейку только у заполненной таблицы (focusInEvent
    // QAbstractItemView), а данные приходят позже фокуса: текущая ячейка ставится вручную.
    if (m_table->hasFocus() && !m_table->currentIndex().isValid() && m_table->rowCount() > 0)
        m_table->selectionModel()->setCurrentIndex(m_table->model()->index(0, 0), QItemSelectionModel::NoUpdate);
    emit reloaded();
}

void SshKeysWidget::setCoreAvailable(int row, bool available)
{
    if (!m_coreStore || row < 0 || row >= m_rows.size())
        return;
    const QJsonObject key = m_rows.at(row).toObject();
    const QString coreName = key.value(QStringLiteral("core_name")).toString();
    const auto done = [this](const ApiResult &result) {
        if (!result.ok)
            QMessageBox::critical(this, QStringLiteral("Хранилище ключей ядра"), result.message);
        reload();
    };
    if (!available) {
        if (coreName.isEmpty())
            return;
        // Отпечаток ключа ядра посчитан по закрытой части, .pub пользователя может ей не соответствовать.
        for (const QJsonValue &value : std::as_const(m_coreKeys))
            if (value.toObject().value(QStringLiteral("name")).toString() == coreName)
                setKeyExcluded(value.toObject().value(QStringLiteral("fingerprint")).toString(), true);
        m_connection->request(QByteArrayLiteral("DELETE"), QStringLiteral("/ssh/keys/%1").arg(encoded(coreName)), QJsonValue(),
                              {}, this, done);
        return;
    }
    if (!coreName.isEmpty())
        return;
    setKeyExcluded(key.value(QStringLiteral("fingerprint")).toString(), false);
    const QString name = key.value(QStringLiteral("name")).toString();
    QFile file(userKeyPath(name));
    if (!file.open(QIODevice::ReadOnly)) {
        QMessageBox::critical(this, QStringLiteral("Хранилище ключей ядра"), file.errorString());
        reload();
        return;
    }
    // Имя в хранилище - то же, если оно свободно; иначе его назначит ядро.
    bool taken = false;
    for (const QJsonValue &value : std::as_const(m_coreKeys))
        taken = taken || value.toObject().value(QStringLiteral("name")).toString() == name;
    QJsonObject body{{QStringLiteral("private"), QString::fromUtf8(file.readAll())}};
    if (!taken)
        body.insert(QStringLiteral("name"), name);
    m_connection->request(QByteArrayLiteral("POST"), QStringLiteral("/ssh/keys/content"), body, {}, this, done);
}

void SshKeysWidget::makeDefault()
{
    const std::optional<QJsonObject> key = selectedKey();
    if (!key)
        return;
    QString name = key->value(QStringLiteral("name")).toString();
    if (m_coreStore) {
        name = key->value(QStringLiteral("core_name")).toString();
        if (name.isEmpty()) {
            QMessageBox::information(this, QStringLiteral("Ключ по умолчанию"),
                                     QStringLiteral("Ядро этот ключ не видит. Сначала поставьте галочку «Доступно ядру»."));
            return;
        }
    } else if (!key->value(QStringLiteral("has_priv")).toBool()) {
        QMessageBox::information(this, QStringLiteral("Ключ по умолчанию"), QStringLiteral("У выбранного ключа нет закрытого файла."));
        return;
    }
    m_connection->request(QByteArrayLiteral("PUT"), QStringLiteral("/ssh/keys-default"),
                          QJsonObject{{QStringLiteral("name"), name}}, {}, this, [this](const ApiResult &result) {
                              if (!result.ok)
                                  QMessageBox::critical(this, QStringLiteral("Ключ по умолчанию"), result.message);
                              reload();
                          });
}

std::optional<QJsonObject> SshKeysWidget::selectedKey()
{
    const QModelIndexList rows = m_table->selectionModel()->selectedRows();
    if (rows.isEmpty() || rows.first().row() >= m_rows.size()) {
        QMessageBox::information(this, QStringLiteral("Управление ключами"), QStringLiteral("Выберите ключ в таблице."));
        return std::nullopt;
    }
    return m_rows.at(rows.first().row()).toObject();
}

void SshKeysWidget::createPair()
{
    QDialog sub(this);
    sub.setWindowTitle(QStringLiteral("Создание пары ключей"));
    auto *layout = new QVBoxLayout(&sub);
    layout->setContentsMargins(10, 10, 10, 10);
    layout->setSpacing(8);
    auto *form = new QFormLayout;
    auto *type = new QComboBox;
    type->addItem(QStringLiteral("Ed25519 (рекомендуется)"), QStringLiteral("ed25519"));
    type->addItem(QStringLiteral("RSA 4096"), QStringLiteral("rsa"));
    type->addItem(QStringLiteral("ECDSA"), QStringLiteral("ecdsa"));
    form->addRow(QStringLiteral("Тип ключа:"), type);
    layout->addLayout(form);
    auto *row = new QHBoxLayout;
    auto *generate = new QPushButton(QStringLiteral("Сгенерировать"));
    auto *cancel = new QPushButton(QStringLiteral("Отмена"));
    row->addStretch();
    row->addWidget(generate);
    row->addWidget(cancel);
    layout->addLayout(row);
    connect(generate, &QPushButton::clicked, &sub, &QDialog::accept);
    connect(cancel, &QPushButton::clicked, &sub, &QDialog::reject);
    if (sub.exec() != QDialog::Accepted)
        return;
    m_connection->request(
        QByteArrayLiteral("POST"), QStringLiteral("/ssh/keys"),
        QJsonObject{{QStringLiteral("key_type"), type->currentData().toString()}}, {}, this,
        [this, typeLabel = type->currentText().section(QLatin1Char(' '), 0, 0) == QLatin1String("RSA")
                               ? QStringLiteral("RSA 4096")
                               : type->currentText().section(QLatin1Char(' '), 0, 0)](const ApiResult &result) {
            if (!result.ok) {
                QMessageBox::critical(this, QStringLiteral("Ошибка"),
                                      QStringLiteral("Ошибка генерации ключей: %1").arg(result.message));
                return;
            }
            reload();
            const QString name = result.object().value(QStringLiteral("name")).toString();
            if (m_coreStore) {
                QMessageBox::information(this, QStringLiteral("SSH ключ"),
                                         QStringLiteral("%1 ключ «%2» создан в хранилище ядра.").arg(typeLabel, name));
                return;
            }
            const QString priv = QDir::toNativeSeparators(m_sshDir + QLatin1Char('/') + name);
            QMessageBox::information(this, QStringLiteral("SSH ключ"),
                                     QStringLiteral("%1 ключи созданы:\n%2\n%3.pub").arg(typeLabel, priv, priv));
        });
}

void SshKeysWidget::deletePair()
{
    const std::optional<QJsonObject> key = selectedKey();
    if (!key)
        return;
    if (!key->value(QStringLiteral("has_priv")).toBool() && !key->value(QStringLiteral("has_pub")).toBool()) {
        QMessageBox::information(this, QStringLiteral("Удаление ключа"), QStringLiteral("Нет файлов для удаления."));
        return;
    }
    const QString name = key->value(QStringLiteral("name")).toString();
    const QString coreName = key->value(QStringLiteral("core_name")).toString();
    const bool userRow = key->value(QStringLiteral("user")).toBool(true);
    QString warn = QStringLiteral("Удалить ключ '%1'?").arg(name);
    if (m_coreStore && userRow)
        warn += QStringLiteral("\n\nБудут удалены файлы ключа из %1%2.")
                    .arg(QDir::toNativeSeparators(m_sshDir),
                         coreName.isEmpty() ? QString() : QStringLiteral(" и ключ из хранилища ядра"));
    else if (m_coreStore)
        warn += QStringLiteral("\n\nКлюч будет удалён из хранилища ядра.");
    if (key->value(QStringLiteral("is_default")).toBool())
        warn += QStringLiteral("\n\nЭто ключ, используемый приложением по умолчанию. "
                               "После удаления SSH-подключения перестанут работать "
                               "до создания нового ключа.");
    if (QMessageBox::question(this, QStringLiteral("Удаление ключа"), warn, QMessageBox::Yes | QMessageBox::No)
        != QMessageBox::Yes)
        return;
    const auto done = [this](const ApiResult &result) {
        if (!result.ok)
            QMessageBox::critical(this, QStringLiteral("Ошибка"), result.message);
        reload();
    };
    if (m_coreStore && userRow) {
        // Ключ пользователя: файлы удаляет клиент, а копию в хранилище ядра - ядро.
        QFile::remove(userKeyPath(name));
        QFile::remove(userKeyPath(name) + QStringLiteral(".pub"));
        if (!coreName.isEmpty()) {
            m_connection->request(QByteArrayLiteral("DELETE"), QStringLiteral("/ssh/keys/%1").arg(encoded(coreName)),
                                  QJsonValue(), {}, this, done);
            return;
        }
        reload();
        return;
    }
    m_connection->request(QByteArrayLiteral("DELETE"), QStringLiteral("/ssh/keys/%1").arg(encoded(name)), QJsonValue(), {},
                          this, done);
}

void SshKeysWidget::exportPair()
{
    const std::optional<QJsonObject> key = selectedKey();
    if (!key)
        return;
    if (!key->value(QStringLiteral("has_priv")).toBool() && !key->value(QStringLiteral("has_pub")).toBool()) {
        QMessageBox::information(this, QStringLiteral("Экспорт"), QStringLiteral("Нет файлов ключей для экспорта."));
        return;
    }
    const QString name = key->value(QStringLiteral("name")).toString();
    const QString path = QFileDialog::getSaveFileName(this, QStringLiteral("Экспорт пары ключей"),
                                                      QStringLiteral("%1_keys.zip").arg(name),
                                                      QStringLiteral("ZIP-архивы (*.zip);;Все файлы (*)"));
    if (path.isEmpty())
        return;
    if (m_coreStore && key->value(QStringLiteral("user")).toBool(true)) {
        // Ключ пользователя: архив собирает клиент из его файлов.
        // Архив собирается в памяти и пишется файлом 0600 (в нём закрытый ключ).
        QBuffer archive;
        archive.open(QIODevice::WriteOnly);
        QZipWriter zip(&archive);
        for (const QString &file : {name, name + QStringLiteral(".pub")}) {
            QFile source(userKeyPath(file));
            if (source.open(QIODevice::ReadOnly))
                zip.addFile(file, source.readAll());
        }
        zip.close();
        QString writeError;
        if (zip.status() != QZipWriter::NoError || !writeKeyFile(path, archive.data(), true, &writeError)) {
            QMessageBox::critical(this, QStringLiteral("Экспорт"),
                                  QStringLiteral("Ошибка экспорта ключей") + (writeError.isEmpty() ? QString() : QStringLiteral(":\n") + writeError));
            return;
        }
        QMessageBox::information(this, QStringLiteral("Экспорт"),
                                 QStringLiteral("Ключ '%1' экспортирован в:\n%2").arg(name, QDir::toNativeSeparators(path)));
        return;
    }
    // Ключ из источника ядра: архив приходит содержимым, файл сохраняет клиент от имени пользователя.
    m_connection->request(
        QByteArrayLiteral("POST"), QStringLiteral("/ssh/keys/%1/export").arg(encoded(name)), QJsonObject{}, {}, this,
        [this, name, path](const ApiResult &result) {
            if (!result.ok) {
                QMessageBox::critical(this, QStringLiteral("Экспорт"),
                                      QStringLiteral("Ошибка экспорта ключей:\n%1").arg(result.message));
                return;
            }
            QString writeError;
            if (!writeKeyFile(path, QByteArray::fromBase64(result.object().value(QStringLiteral("data")).toString().toLatin1()),
                              true, &writeError)) {
                QMessageBox::critical(this, QStringLiteral("Экспорт"), writeError);
                return;
            }
            QMessageBox::information(this, QStringLiteral("Экспорт"),
                                     QStringLiteral("Ключ '%1' экспортирован в:\n%2").arg(name, QDir::toNativeSeparators(path)));
        });
}

void SshKeysWidget::importKey(const QString &path)
{
    // Файл читает клиент (от имени пользователя), ядру уходит содержимое: ядро службы файлов пользователя не читает.
    QList<QPair<QString, QString>> items;  // имя ключа (может быть пустым) и текст закрытой части
    const auto nameFor = [this](const QString &base) {
        // Имя файла берётся, если оно стандартное и не занято: иначе имя назначит ядро.
        if (keyTypeForName(base).isEmpty())
            return QString();
        // Занятость проверяется среди ключей ядра: в режиме хранилища - в нём, иначе среди файлов каталога.
        for (const QJsonValue &value : std::as_const(m_coreStore ? m_coreKeys : m_rows))
            if (value.toObject().value(QStringLiteral("name")).toString() == base)
                return QString();
        return base;
    };
    if (path.endsWith(QLatin1String(".zip"), Qt::CaseInsensitive)) {
        QZipReader zip(path);
        for (const QZipReader::FileInfo &info : zip.fileInfoList()) {
            const QString base = QFileInfo(info.filePath).fileName();
            if (info.isFile && !base.endsWith(QLatin1String(".pub")) && !keyTypeForName(base).isEmpty())
                items.append({nameFor(base), QString::fromUtf8(zip.fileData(info.filePath))});
        }
        if (items.isEmpty()) {
            QMessageBox::critical(this, QStringLiteral("Импорт"),
                                  QStringLiteral("В архиве не найдено закрытых ключей (id_ed25519, id_rsa, id_ecdsa)."));
            return;
        }
    } else {
        if (path.endsWith(QLatin1String(".pub"))) {
            QMessageBox::critical(this, QStringLiteral("Импорт"),
                                  QStringLiteral("Нужен закрытый ключ, а не открытый (.pub): выберите файл без расширения."));
            return;
        }
        QFile source(path);
        if (!source.open(QIODevice::ReadOnly)) {
            QMessageBox::critical(this, QStringLiteral("Импорт"), source.errorString());
            return;
        }
        items.append({nameFor(QFileInfo(path).fileName()), QString::fromUtf8(source.readAll())});
    }
    addContents(items);
}

void SshKeysWidget::addContents(const QList<QPair<QString, QString>> &items)
{
    // Ключи уходят ядру по одному: следующий после успеха предыдущего; первая ошибка прерывает импорт.
    auto added = std::make_shared<QStringList>();
    auto step = std::make_shared<std::function<void(int)>>();
    QPointer<SshKeysWidget> self(this);
    *step = [self, items, added, step](int index) {
        if (!self)
            return;
        if (index >= items.size()) {
            self->reload();
            QMessageBox::information(self, QStringLiteral("Импорт"),
                                     QStringLiteral("Ключ «%1» добавлен%2.")
                                         .arg(added->join(QStringLiteral("», «")),
                                              self->m_coreStore ? QStringLiteral(" в хранилище ядра")
                                                                : QStringLiteral(" в ~/.ssh")));
            return;
        }
        QJsonObject body{{QStringLiteral("private"), items.at(index).second}};
        if (!items.at(index).first.isEmpty())
            body.insert(QStringLiteral("name"), items.at(index).first);
        self->m_connection->request(QByteArrayLiteral("POST"), QStringLiteral("/ssh/keys/content"), body, {}, self,
                                    [self, added, step, index](const ApiResult &result) {
                                        if (!result.ok) {
                                            QMessageBox::critical(self, QStringLiteral("Импорт"), result.message);
                                            self->reload();
                                            return;
                                        }
                                        added->append(result.object().value(QStringLiteral("name")).toString());
                                        (*step)(index + 1);
                                    });
    };
    (*step)(0);
}

void SshKeysWidget::pasteKey()
{
    QDialog sub(this);
    sub.setWindowTitle(QStringLiteral("Добавить ключ текстом"));
    sub.resize(520, 360);
    auto *layout = new QVBoxLayout(&sub);
    layout->addWidget(new QLabel(QStringLiteral("Вставьте закрытый ключ целиком (от «-----BEGIN» до «-----END»). "
                                                "Ключ с паролем ядро использовать не может.")));
    auto *text = new QPlainTextEdit;
    text->setPlaceholderText(QStringLiteral("-----BEGIN OPENSSH PRIVATE KEY-----\n..."));
    layout->addWidget(text, 1);
    auto *form = new QFormLayout;
    auto *name = new QLineEdit;
    name->setPlaceholderText(QStringLiteral("по типу ключа (id_ed25519, id_rsa, id_ecdsa)"));
    form->addRow(QStringLiteral("Имя:"), name);
    layout->addLayout(form);
    auto *buttons = new QDialogButtonBox;
    buttons->addButton(QStringLiteral("Добавить"), QDialogButtonBox::AcceptRole);
    buttons->addButton(QStringLiteral("Отмена"), QDialogButtonBox::RejectRole);
    connect(buttons, &QDialogButtonBox::accepted, &sub, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &sub, &QDialog::reject);
    layout->addWidget(buttons);
    if (sub.exec() != QDialog::Accepted || text->toPlainText().trimmed().isEmpty())
        return;
    addContents({{name->text().trimmed(), text->toPlainText()}});
}

void SshKeysWidget::copyPublic()
{
    const std::optional<QJsonObject> key = selectedKey();
    if (!key)
        return;
    const QString name = key->value(QStringLiteral("name")).toString();
    const auto copied = [this, name](const QString &text, const QString &fingerprint) {
        QGuiApplication::clipboard()->setText(text);
        QMessageBox::information(this, QStringLiteral("Открытый ключ"),
                                 QStringLiteral("Открытый ключ «%1» скопирован в буфер обмена.\nОтпечаток: %2").arg(name, fingerprint));
    };
    // Ключ пользователя, которого нет в хранилище ядра: открытая часть - файл .pub или выводится из закрытого.
    const QString coreName = key->value(QStringLiteral("core_name")).toString();
    if (m_coreStore && coreName.isEmpty()) {
        QFile pub(userKeyPath(name) + QStringLiteral(".pub"));
        QFile priv(userKeyPath(name));
        if (pub.open(QIODevice::ReadOnly)) {
            copied(QString::fromUtf8(pub.readAll()).trimmed(), key->value(QStringLiteral("fingerprint")).toString());
            return;
        }
        if (!priv.open(QIODevice::ReadOnly)) {
            QMessageBox::critical(this, QStringLiteral("Открытый ключ"), QStringLiteral("У ключа нет открытой части."));
            return;
        }
        m_connection->request(QByteArrayLiteral("POST"), QStringLiteral("/ssh/key-info"),
                              QJsonObject{{QStringLiteral("private"), QString::fromUtf8(priv.readAll())}}, {}, this,
                              [this, copied](const ApiResult &result) {
                                  const QString text = result.object().value(QStringLiteral("public")).toString();
                                  if (!result.ok || text.isEmpty()) {
                                      QMessageBox::critical(this, QStringLiteral("Открытый ключ"),
                                                            result.ok ? result.object().value(QStringLiteral("error")).toString()
                                                                      : result.message);
                                      return;
                                  }
                                  copied(text, result.object().value(QStringLiteral("fingerprint")).toString());
                              });
        return;
    }
    m_connection->get(QStringLiteral("/ssh/keys/%1/public").arg(encoded(m_coreStore ? coreName : name)), this,
                      [this, copied](const ApiResult &result) {
                          if (!result.ok || result.object().value(QStringLiteral("public")).toString().isEmpty()) {
                              QMessageBox::critical(this, QStringLiteral("Открытый ключ"),
                                                    result.ok ? QStringLiteral("У ключа нет открытой части.") : result.message);
                              return;
                          }
                          copied(result.object().value(QStringLiteral("public")).toString(),
                                 result.object().value(QStringLiteral("fingerprint")).toString());
                      });
}

void SshKeysWidget::extractPublic()
{
    const std::optional<QJsonObject> key = selectedKey();
    if (!key)
        return;
    if (!key->value(QStringLiteral("has_priv")).toBool()) {
        QMessageBox::information(this, QStringLiteral("Извлечение public"), QStringLiteral("У выбранного ключа нет закрытого файла."));
        return;
    }
    const QString name = key->value(QStringLiteral("name")).toString();
    if (m_coreStore) {
        if (!key->value(QStringLiteral("user")).toBool(true)) {
            QMessageBox::information(this, QStringLiteral("Извлечение public"),
                                     QStringLiteral("У ключа ядра открытая часть хранится вместе с закрытой."));
            return;
        }
        // Ключ пользователя: открытый ключ выводит ядро из содержимого, файл .pub пишет клиент.
        QFile source(userKeyPath(name));
        if (!source.open(QIODevice::ReadOnly)) {
            QMessageBox::critical(this, QStringLiteral("Извлечение public"), source.errorString());
            return;
        }
        m_connection->request(QByteArrayLiteral("POST"), QStringLiteral("/ssh/key-info"),
                              QJsonObject{{QStringLiteral("private"), QString::fromUtf8(source.readAll())}}, {}, this,
                              [this, name](const ApiResult &result) {
                                  const QString pub = result.object().value(QStringLiteral("public")).toString();
                                  QString error = result.ok ? result.object().value(QStringLiteral("error")).toString() : result.message;
                                  if (pub.isEmpty() || !error.isEmpty()
                                      || !writeKeyFile(userKeyPath(name) + QStringLiteral(".pub"),
                                                       (pub + QStringLiteral(" dno-tool-generated-key\n")).toUtf8(), false, &error)) {
                                      QMessageBox::critical(this, QStringLiteral("Извлечение public"),
                                                            QStringLiteral("Не удалось извлечь открытый ключ:\n%1").arg(error));
                                      return;
                                  }
                                  reload();
                                  QMessageBox::information(this, QStringLiteral("Извлечение public"),
                                                           QStringLiteral("Открытый ключ извлечён в:\n%1")
                                                               .arg(QDir::toNativeSeparators(userKeyPath(name) + QStringLiteral(".pub"))));
                              });
        return;
    }
    m_connection->request(QByteArrayLiteral("POST"), QStringLiteral("/ssh/keys/%1/public").arg(encoded(name)), QJsonValue(),
                          {}, this, [this](const ApiResult &result) {
                              if (!result.ok) {
                                  QMessageBox::critical(this, QStringLiteral("Извлечение public"),
                                                        QStringLiteral("Не удалось извлечь открытый ключ:\n%1").arg(result.message));
                                  return;
                              }
                              reload();
                              QMessageBox::information(this, QStringLiteral("Извлечение public"),
                                                       QStringLiteral("Открытый ключ извлечён в:\n%1")
                                                           .arg(result.object().value(QStringLiteral("path")).toString()));
                          });
}

void SshKeysWidget::showKnownHosts()
{
    KnownHostsDialog dialog(m_connection, this);
    dialog.exec();
}

// --- KnownHostsDialog ------------------------------------------------------------------

SshKeysDialog::SshKeysDialog(CoreConnection *connection, QWidget *parent) : QDialog(parent)
{
    setSizeGripEnabled(true);
    setWindowTitle(QStringLiteral("Управление SSH ключами"));
    resize(680, 420);
    auto *layout = new QVBoxLayout(this);
    m_widget = new SshKeysWidget(connection, this);
    // Кнопки в два ряда и действия «Вставить текст…», «Копировать public», как на вкладке «Ключи SSH» окна ядра.
    m_widget->setExtendedActions(true);
    connect(m_widget, &SshKeysWidget::reloaded, this, &SshKeysDialog::reloaded);
    layout->addWidget(m_widget);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    layout->addWidget(buttons);
}

KnownHostsDialog::KnownHostsDialog(CoreConnection *connection, QWidget *parent) : QDialog(parent), m_connection(connection)
{
    setSizeGripEnabled(true);
    setWindowTitle(QStringLiteral("Список known_hosts"));
    resize(800, 400);
    auto *layout = new QVBoxLayout(this);
    m_table = new QTableWidget(0, 3);
    m_table->setHorizontalHeaderLabels({QStringLiteral("Хост"), QStringLiteral("Тип ключа"), QStringLiteral("Ключ")});
    m_table->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_table->setSelectionMode(QAbstractItemView::SingleSelection);
    m_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    layout->addWidget(m_table);
    auto *row = new QHBoxLayout;
    auto *remove = new QPushButton(QStringLiteral("Удалить выбранную"));
    auto *clear = new QPushButton(QStringLiteral("Очистить всё"));
    row->addWidget(remove);
    row->addWidget(clear);
    row->addStretch();
    auto *close = new QPushButton(QStringLiteral("Закрыть"));
    close->setDefault(true);
    row->addWidget(close, 0, Qt::AlignRight);
    layout->addLayout(row);
    m_table->horizontalHeader()->setStretchLastSection(true);
    // Сначала вопрос, затем текущая строка (без неё - ничего).
    connect(remove, &QPushButton::clicked, this, [this] {
        if (QMessageBox::question(this, QStringLiteral("Подтверждение удаления"),
                                  QStringLiteral("Вы уверены, что хотите удалить данную запись?"),
                                  QMessageBox::Yes | QMessageBox::No)
            != QMessageBox::Yes)
            return;
        const int current = m_table->currentRow();
        if (current < 0)
            return;
        QJsonArray entries;
        for (int r = 0; r < m_table->rowCount(); ++r) {
            if (r == current)
                continue;
            entries.append(QJsonObject{{QStringLiteral("host"), m_table->item(r, 0)->text()},
                                       {QStringLiteral("type"), m_table->item(r, 1)->text()},
                                       {QStringLiteral("key"), m_table->item(r, 2)->text()}});
        }
        save(entries);
    });
    connect(clear, &QPushButton::clicked, this, [this] {
        if (QMessageBox::question(this, QStringLiteral("Подтверждение удаления"),
                                  QStringLiteral("Вы уверены, что хотите очистить список?"),
                                  QMessageBox::Yes | QMessageBox::No)
            == QMessageBox::Yes)
            save({});
    });
    connect(close, &QPushButton::clicked, this, &QWidget::close);
    reload();
}

void KnownHostsDialog::reload()
{
    m_connection->get(QStringLiteral("/ssh/keys"), this, [this](const ApiResult &result) {
        if (!result.ok)
            return;
        // Ядро системных данных ~/.ssh не читает: окно показывает и правит файл пользователя само.
        m_userFile = result.object().value(QStringLiteral("core_store")).toBool();
        if (m_userFile) {
            if (const auto entries = userKnownHosts())
                fill(*entries);
            return;
        }
        m_connection->get(QStringLiteral("/ssh/known-hosts"), this, [this](const ApiResult &listed) {
            if (listed.ok)
                fill(listed.object().value(QStringLiteral("entries")).toArray());
        });
    });
}

void KnownHostsDialog::fill(const QJsonArray &entries)
{
    m_table->setRowCount(static_cast<int>(entries.size()));
    for (int i = 0; i < entries.size(); ++i) {
        const QJsonObject entry = entries.at(i).toObject();
        m_table->setItem(i, 0, new QTableWidgetItem(entry.value(QStringLiteral("host")).toString()));
        m_table->setItem(i, 1, new QTableWidgetItem(entry.value(QStringLiteral("type")).toString()));
        m_table->setItem(i, 2, new QTableWidgetItem(entry.value(QStringLiteral("key")).toString()));
    }
    // Как в окне SSH-ключей: данные пришли после фокуса, текущая ячейка - как при фокусе.
    if (m_table->hasFocus() && !m_table->currentIndex().isValid() && m_table->rowCount() > 0)
        m_table->selectionModel()->setCurrentIndex(m_table->model()->index(0, 0), QItemSelectionModel::NoUpdate);
}

void KnownHostsDialog::save(const QJsonArray &entries)
{
    if (m_userFile) {
        QString error;
        if (!keepUserKnownHosts(entries, &error))
            QMessageBox::critical(this, QStringLiteral("Ошибка"), error);
        reload();
        return;
    }
    m_connection->request(QByteArrayLiteral("PUT"), QStringLiteral("/ssh/known-hosts"),
                          QJsonObject{{QStringLiteral("entries"), entries}}, {}, this, [this](const ApiResult &result) {
                              if (!result.ok)
                                  QMessageBox::critical(this, QStringLiteral("Ошибка"), result.message);
                              reload();
                          });
}

} // namespace dno
