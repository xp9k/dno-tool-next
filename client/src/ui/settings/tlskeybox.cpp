#include "ui/settings/tlskeybox.h"

#include "core/coreconnection.h"
#include "ui/common/hintlabel.h"

#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QJsonArray>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QSaveFile>
#include <QVBoxLayout>

namespace dno {

namespace {

// Файл ключа больше этого - не ключ (столько же принимает ядро).
constexpr qint64 MaxKeyFile = 16 * 1024;

// Записать файл целиком; закрытый ключ - с правами только владельца ещё до появления на месте.
bool writeFile(const QString &path, const QByteArray &data, bool secret, QString *error)
{
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        *error = file.errorString();
        return false;
    }
    if (secret)
        file.setPermissions(QFile::ReadOwner | QFile::WriteOwner);
    if (file.write(data) != data.size() || !file.commit()) {
        *error = file.errorString();
        return false;
    }
    return true;
}

// Пароль файла ключа с повтором; false - отмена.
bool askKeyPassword(QWidget *parent, QString *password)
{
    QDialog dialog(parent);
    dialog.setWindowTitle(QStringLiteral("Экспорт ключа TLS"));
    auto *layout = new QVBoxLayout(&dialog);
    auto *form = new QFormLayout;
    auto *first = new QLineEdit;
    auto *second = new QLineEdit;
    first->setEchoMode(QLineEdit::Password);
    second->setEchoMode(QLineEdit::Password);
    form->addRow(QStringLiteral("Пароль файла:"), first);
    form->addRow(QStringLiteral("Повтор:"), second);
    layout->addLayout(form);
    layout->addWidget(new HintLabel(QStringLiteral(
        "Ключ открывает экраны хостов без пароля VNC и управляет DNO Recovery. Храните файл и пароль отдельно.")));
    auto *error = new QLabel;
    error->setStyleSheet(QStringLiteral("color: #d9534f;"));
    layout->addWidget(error);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    layout->addWidget(buttons);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, [&] {
        if (first->text().isEmpty())
            error->setText(QStringLiteral("Введите пароль файла"));
        else if (first->text() != second->text())
            error->setText(QStringLiteral("Пароли не совпадают"));
        else
            dialog.accept();
    });
    if (dialog.exec() != QDialog::Accepted)
        return false;
    *password = first->text();
    return true;
}

} // namespace

TlsKeyBox::TlsKeyBox(CoreConnection *connection, QWidget *parent)
    : QGroupBox(QStringLiteral("Ключ TLS ядра"), parent), m_connection(connection)
{
    auto *layout = new QVBoxLayout(this);
    auto *form = new QFormLayout;
    m_state = new QLabel;
    m_state->setObjectName(QStringLiteral("tlsKeyState"));
    m_state->setWordWrap(true);
    form->addRow(QStringLiteral("Действует:"), m_state);
    m_fingerprint = new QLabel;
    m_fingerprint->setObjectName(QStringLiteral("tlsKeyFingerprint"));
    m_fingerprint->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
    m_fingerprint->setToolTip(QStringLiteral("SHA-256 сертификата ядра. У ядер с одним ключом отпечатки совпадают."));
    form->addRow(QStringLiteral("Отпечаток:"), m_fingerprint);
    layout->addLayout(form);
    layout->addWidget(new HintLabel(QStringLiteral(
        "Этим ключом ядро подтверждает себя kmsvnc, DNO Recovery и установщику системы. Действует только один ключ: "
        "после смены хосты нужно настроить заново.")));

    auto *buttons = new QHBoxLayout;
    const auto button = [buttons](const QString &text, const char *name, const QString &tip) {
        auto *result = new QPushButton(text);
        result->setObjectName(QLatin1String(name));
        result->setToolTip(tip);
        buttons->addWidget(result);
        return result;
    };
    m_generate = button(QStringLiteral("Создать новый…"), "tlsKeyGenerate", QStringLiteral("Случайный ключ этого ядра"));
    m_import = button(QStringLiteral("Импорт…"), "tlsKeyImport",
                      QStringLiteral("Закрытый ключ Ed25519 из файла PEM, например ключ другого ядра"));
    m_export = button(QStringLiteral("Экспорт…"), "tlsKeyExport", QStringLiteral("Действующий ключ в файл PEM под паролем"));
    m_reset = button(QStringLiteral("Вернуть встроенный"), "tlsKeyReset",
                     QStringLiteral("Ключ этой сборки программы, одинаковый у всех её копий"));
    buttons->addStretch(1);
    m_profile = button(QStringLiteral("Профиль для USB…"), "tlsKeyProfile",
                       QStringLiteral("Файл recovery.conf с открытым ключом этого ядра для флешки DNO Recovery"));
    layout->addLayout(buttons);
    m_status = new QLabel;
    m_status->setWordWrap(true);
    m_status->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_status->hide();
    layout->addWidget(m_status);
    connect(this, &TlsKeyBox::status, this, &TlsKeyBox::showStatus);

    connect(m_generate, &QPushButton::clicked, this, [this] {
        const QString title = QStringLiteral("Новый ключ TLS");
        if (confirmChange(title))
            change(title, QByteArrayLiteral("/tls-key/generate"), {}, QStringLiteral("Создан новый ключ TLS ядра"));
    });
    connect(m_reset, &QPushButton::clicked, this, [this] {
        const QString title = QStringLiteral("Встроенный ключ TLS");
        if (confirmChange(title))
            change(title, QByteArrayLiteral("/tls-key/reset"), {}, QStringLiteral("Действует встроенный ключ TLS"));
    });
    connect(m_import, &QPushButton::clicked, this, &TlsKeyBox::chooseImport);
    connect(m_export, &QPushButton::clicked, this, &TlsKeyBox::chooseExport);
    connect(m_profile, &QPushButton::clicked, this, &TlsKeyBox::chooseProfile);
    // Ключ меняют и другие программы, и импорт данных: состояние перечитывается по событию ядра.
    connect(connection, &CoreConnection::eventReceived, this, [this](const QJsonObject &event) {
        if (event.value(QStringLiteral("type")).toString() == QLatin1String("settings.changed")
            && event.value(QStringLiteral("data")).toObject().value(QStringLiteral("keys")).toArray().contains(QStringLiteral("tls")))
            reload();
    });
    connect(connection, &CoreConnection::resyncRequired, this, &TlsKeyBox::reload);
    // Окно могли открыть до подключения к ядру: состояние читается, когда связь появилась.
    connect(connection, &CoreConnection::stateChanged, this, [this] {
        if (m_connection->isConnected())
            reload();
    });
    updateButtons();
    reload();
}

void TlsKeyBox::showStatus(const QString &text, bool error)
{
    m_status->setStyleSheet(error ? QStringLiteral("color: #d9534f;") : QString());
    m_status->setText(text);
    m_status->setVisible(!text.isEmpty());
}

QString TlsKeyBox::changeWarning(bool custom)
{
    QString text = QStringLiteral(
        "Сменить ключ TLS ядра? Хосты, настроенные на нынешний ключ, нужно будет настроить заново:\n\n"
        "- kmsvnc: повторите установку VNC в мастере настройки. До этого экран открывается только по паролю VNC, "
        "а если вход по паролю выключен, не открывается совсем;\n"
        "- установленный DNO Recovery: обновите настройки массовой установкой Recovery;\n"
        "- флешки DNO Recovery: замените на них recovery.conf (кнопка «Профиль для USB…»).");
    if (custom)
        text += QStringLiteral("\n\nНынешний ключ будет удалён. Если он ещё понадобится, сначала сохраните его кнопкой "
                               "«Экспорт…».");
    return text;
}

bool TlsKeyBox::confirmChange(const QString &title)
{
    return QMessageBox::question(this, title, changeWarning(m_custom && !m_broken), QMessageBox::Yes | QMessageBox::No,
                                 QMessageBox::No)
        == QMessageBox::Yes;
}

void TlsKeyBox::reload()
{
    m_connection->get(QStringLiteral("/tls-key"), this, [this](const ApiResult &result) {
        if (result.ok)
            showInfo(result.object());
    });
}

void TlsKeyBox::showInfo(const QJsonObject &info)
{
    const QString error = info.value(QStringLiteral("error")).toString();
    m_loaded = true;
    m_custom = info.value(QStringLiteral("custom")).toBool();
    m_broken = !error.isEmpty();
    QString state = m_broken   ? error
                    : m_custom ? QStringLiteral("свой ключ этого ядра")
                               : QStringLiteral("встроенный ключ сборки, одинаковый у всех её копий");
    if (!m_connection->canManageMachine())
        state += QStringLiteral(". Менять ключ может только администратор");
    m_state->setText(state);
    m_state->setStyleSheet(m_broken ? QStringLiteral("color: #d9534f;") : QString());
    m_fingerprint->setText(info.value(QStringLiteral("fingerprint")).toString());
    updateButtons();
}

QString TlsKeyBox::summary() const
{
    if (!m_loaded)
        return QStringLiteral("состояние не получено");
    if (m_broken)
        return m_state->text();
    // Начала отпечатка хватает, чтобы сверить ключи двух программ на глаз.
    return QStringLiteral("%1, отпечаток %2…")
        .arg(m_custom ? QStringLiteral("свой") : QStringLiteral("встроенный"), m_fingerprint->text().left(16));
}

void TlsKeyBox::updateButtons()
{
    const bool editable = m_loaded && m_connection->canManageMachine();
    m_generate->setEnabled(editable);
    m_import->setEnabled(editable);
    m_export->setEnabled(editable && !m_broken);
    m_reset->setEnabled(editable && m_custom);
    m_profile->setEnabled(m_loaded && !m_broken);
}

void TlsKeyBox::change(const QString &title, const QByteArray &path, const QJsonObject &body, const QString &done)
{
    m_connection->request(QByteArrayLiteral("POST"), QString::fromLatin1(path), body, {}, this,
                          [this, title, done](const ApiResult &result) {
                              if (!result.ok) {
                                  emit status(QStringLiteral("%1: %2").arg(title, result.message), true);
                                  return;
                              }
                              showInfo(result.object());
                              emit status(done, false);
                          });
}

void TlsKeyBox::chooseImport()
{
    const QString title = QStringLiteral("Импорт ключа TLS");
    const QString path = QFileDialog::getOpenFileName(this, title, QDir::homePath(),
                                                      QStringLiteral("Ключ PEM (*.pem *.key);;Все файлы (*)"));
    if (path.isEmpty())
        return;
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly) || file.size() > MaxKeyFile) {
        emit status(file.isOpen() ? QStringLiteral("Файл слишком большой для ключа") : file.errorString(), true);
        return;
    }
    const QString content = QString::fromUtf8(file.readAll());
    QString password;
    if (content.contains(QLatin1String("ENCRYPTED"))) {
        bool ok = false;
        password = QInputDialog::getText(this, title, QStringLiteral("Пароль файла ключа:"), QLineEdit::Password,
                                         QString(), &ok);
        if (!ok)
            return;
    }
    if (confirmChange(title))
        importText(content, password);
}

void TlsKeyBox::importText(const QString &content, const QString &password)
{
    change(QStringLiteral("Импорт ключа TLS"), QByteArrayLiteral("/tls-key/import"),
           QJsonObject{{QStringLiteral("content"), content}, {QStringLiteral("password"), password}},
           QStringLiteral("Ключ TLS ядра импортирован"));
}

void TlsKeyBox::chooseExport()
{
    QString password;
    if (!askKeyPassword(this, &password))
        return;
    const QString path = QFileDialog::getSaveFileName(this, QStringLiteral("Экспорт ключа TLS"),
                                                      QDir::homePath() + QStringLiteral("/dno-tool-tls-key.pem"),
                                                      QStringLiteral("Ключ PEM (*.pem);;Все файлы (*)"));
    if (!path.isEmpty())
        exportTo(path, password);
}

void TlsKeyBox::exportTo(const QString &path, const QString &password)
{
    m_connection->request(QByteArrayLiteral("POST"), QStringLiteral("/tls-key/export"),
                          QJsonObject{{QStringLiteral("password"), password}}, {}, this, [this, path](const ApiResult &result) {
                              QString error = result.message;
                              if (result.ok
                                  && writeFile(path, result.object().value(QStringLiteral("content")).toString().toUtf8(), true, &error)) {
                                  emit status(QStringLiteral("Ключ TLS сохранён: %1").arg(QDir::toNativeSeparators(path)), false);
                                  return;
                              }
                              emit status(QStringLiteral("Экспорт ключа TLS: %1").arg(error), true);
                          });
}

void TlsKeyBox::chooseProfile()
{
    const QString path = QFileDialog::getSaveFileName(this, QStringLiteral("Профиль для USB"),
                                                      QDir::homePath() + QStringLiteral("/recovery.conf"),
                                                      QStringLiteral("Профиль DNO Recovery (*.conf);;Все файлы (*)"));
    if (!path.isEmpty())
        saveProfile(path);
}

void TlsKeyBox::saveProfile(const QString &path)
{
    m_connection->get(QStringLiteral("/tls-key/recovery-conf"), this, [this, path](const ApiResult &result) {
        QString error = result.message;
        if (!result.ok
            || !writeFile(path, result.object().value(QStringLiteral("content")).toString().toUtf8(), false, &error)) {
            emit status(QStringLiteral("Профиль для USB: %1").arg(error), true);
            return;
        }
        const QString address = result.object().value(QStringLiteral("address")).toString();
        emit status(QStringLiteral("Профиль сохранён: %1. Замените им EFI/BOOT/recovery.conf на флешке. %2")
                        .arg(QDir::toNativeSeparators(path),
                             address.isEmpty()
                                 ? QStringLiteral("Адрес ядра в нём пуст: впишите его в строку address, чтобы Recovery "
                                                  "подключался сам.")
                                 : QStringLiteral("Адрес ядра: %1.").arg(address)),
                    false);
    });
}

} // namespace dno
