#include "ui/settings/storagetabs.h"
#include "ui/common/hintlabel.h"

#include "core/coreconnection.h"
#include "core/corelauncher.h"
#include "core/servicecontrol.h"
#include "core/sessionuser.h"
#include "core/storagelocation.h"
#include "protocol/paths.h"

#include <QCheckBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QJsonArray>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QProcess>
#include <QPushButton>
#include <QRadioButton>
#include <QSaveFile>
#include <QSpinBox>
#include <QTimer>
#include <QVBoxLayout>

namespace dno {

namespace {

// Действия со службой могут ждать подтверждения UAC/pkexec (ядро ждёт до 180 с).
constexpr int ElevationTimeoutMs = 200'000;

QString sizeText(qint64 bytes)
{
    if (bytes < 1024 * 1024)
        return QStringLiteral("%1 КиБ").arg(qMax<qint64>(1, bytes / 1024));
    return QStringLiteral("%1 МиБ").arg(double(bytes) / (1024 * 1024), 0, 'f', 1);
}

QLabel *note(const QString &text)
{
    return new HintLabel(text);
}

QString reportText(const QJsonObject &object)
{
    QStringList lines;
    for (const QJsonValue &line : object.value(QStringLiteral("report")).toArray())
        lines.append(line.toString());
    return lines.join(QLatin1Char('\n'));
}

// Пароль экспорта: пусто - без паролей.
bool askExportPassword(QWidget *parent, QString *password)
{
    QDialog dialog(parent);
    dialog.setWindowTitle(QStringLiteral("Экспорт данных"));
    auto *layout = new QVBoxLayout(&dialog);
    auto *withSecrets = new QCheckBox(QStringLiteral("Включить пароли (учётные данные, ноды, LDAP, ключи SSH)"));
    auto *form = new QFormLayout;
    auto *first = new QLineEdit;
    auto *second = new QLineEdit;
    first->setEchoMode(QLineEdit::Password);
    second->setEchoMode(QLineEdit::Password);
    form->addRow(QStringLiteral("Пароль экспорта:"), first);
    form->addRow(QStringLiteral("Повтор:"), second);
    auto *hint = note(QStringLiteral("Этим паролем шифруются только пароли и закрытые ключи. Сам архив - обычный zip: хосты с адресами, логины, задачи и настройки в нём открыты любому архиватору. Храните файл как секретный."));
    auto *error = new QLabel;
    error->setStyleSheet(QStringLiteral("color: #d9534f;"));
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    layout->addWidget(withSecrets);
    layout->addLayout(form);
    layout->addWidget(hint);
    layout->addWidget(error);
    layout->addWidget(buttons);
    const auto sync = [&] {
        first->setEnabled(withSecrets->isChecked());
        second->setEnabled(withSecrets->isChecked());
    };
    sync();
    QObject::connect(withSecrets, &QCheckBox::toggled, &dialog, sync);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, [&] {
        if (withSecrets->isChecked() && (first->text().isEmpty() || first->text() != second->text())) {
            error->setText(first->text().isEmpty() ? QStringLiteral("Введите пароль экспорта")
                                                   : QStringLiteral("Пароли не совпадают"));
            return;
        }
        dialog.accept();
    });
    if (dialog.exec() != QDialog::Accepted)
        return false;
    *password = withSecrets->isChecked() ? first->text() : QString();
    return true;
}

} // namespace

// --- Хранение данных -----------------------------------------------------------------

StorageTab::StorageTab(CoreConnection *connection, QWidget *parent) : QWidget(parent), m_connection(connection)
{
    auto *layout = new QVBoxLayout(this);
    m_current = new QLabel(QStringLiteral("Загрузка…"));
    m_current->setWordWrap(true);
    m_current->setTextInteractionFlags(Qt::TextSelectableByMouse);
    layout->addWidget(m_current);

    auto *group = new QGroupBox(QStringLiteral("Место хранения"));
    auto *groupLayout = new QVBoxLayout(group);
    m_user = new QRadioButton(QStringLiteral("Пользовательские данные"));
    m_system = new QRadioButton(QStringLiteral("Системные данные"));
    m_rights = note(QString());
    groupLayout->addWidget(m_user);
    groupLayout->addWidget(m_system);
    groupLayout->addWidget(m_rights);
    m_apply = new QPushButton(QStringLiteral("Переключить…"));
    auto *row = new QHBoxLayout;
    row->addStretch(1);
    row->addWidget(m_apply);
    groupLayout->addLayout(row);
    layout->addWidget(group);
    QLabel *storageNote = note(QStringLiteral("Ключи SSH пользователя всегда остаются в ~/.ssh. Веб-сервер и ноды "
                                              "работают с данными своего ядра (с пользовательскими - пока открыта "
                                              "программа). Системные данные доступны "
                                              "только при запуске от имени администратора; при смене места "
                                              "хранения программа перезапускается."));
    layout->addWidget(storageNote);
    // Переносная сборка: данные всегда в папке программы, выбирать нечего.
    group->setVisible(!paths::isPortable());
    storageNote->setVisible(!paths::isPortable());

    // Хранилище образов разделов: туда по умолчанию сохраняются образы, его список видит консоль DNO Recovery.
    auto *images = new QGroupBox(QStringLiteral("Хранилище образов разделов"));
    auto *imagesLayout = new QVBoxLayout(images);
    auto *imagesRow = new QHBoxLayout;
    m_imageDir = new QLineEdit;
    m_imageDir->setObjectName(QStringLiteral("imageStoreDir"));
    auto *imagesBrowse = new QPushButton(QStringLiteral("Обзор…"));
    m_imageSave = new QPushButton(QStringLiteral("Сохранить"));
    imagesRow->addWidget(m_imageDir, 1);
    imagesRow->addWidget(imagesBrowse);
    imagesRow->addWidget(m_imageSave);
    imagesLayout->addLayout(imagesRow);
    m_imageNote = note(QString());
    imagesLayout->addWidget(m_imageNote);
    // Образы ISO для установки системы с консоли DNO Recovery (по сети).
    auto *isoRow = new QHBoxLayout;
    isoRow->addWidget(new QLabel(QStringLiteral("Папка образов ISO:")));
    m_isoDir = new QLineEdit;
    m_isoDir->setObjectName(QStringLiteral("isoStoreDir"));
    auto *isoBrowse = new QPushButton(QStringLiteral("Обзор…"));
    isoRow->addWidget(m_isoDir, 1);
    isoRow->addWidget(isoBrowse);
    imagesLayout->addLayout(isoRow);
    layout->addWidget(images);
    connect(isoBrowse, &QPushButton::clicked, this, [this] {
        const QString dir = QFileDialog::getExistingDirectory(this, QStringLiteral("Папка образов ISO"),
                                                              m_isoDir->text().isEmpty() ? m_isoDir->placeholderText()
                                                                                         : m_isoDir->text());
        if (!dir.isEmpty())
            m_isoDir->setText(QDir::toNativeSeparators(dir));
    });
    isoBrowse->setEnabled(m_connection->canManageMachine());
    m_isoDir->setReadOnly(!m_connection->canManageMachine());

    // Приём подключений DNO Recovery: хост, загруженный в Recovery вручную, сам подключается к ядру.
    auto *recovery = new QGroupBox(QStringLiteral("Подключения DNO Recovery"));
    auto *recoveryLayout = new QVBoxLayout(recovery);
    auto *recoveryRow = new QHBoxLayout;
    m_recoveryListen = new QCheckBox(QStringLiteral("Принимать подключения на порту"));
    m_recoveryListen->setObjectName(QStringLiteral("recoveryListen"));
    m_recoveryPort = new QSpinBox;
    m_recoveryPort->setObjectName(QStringLiteral("recoveryPort"));
    m_recoveryPort->setRange(1, 65535);
    m_recoveryPort->setValue(8810);
    m_recoverySave = new QPushButton(QStringLiteral("Сохранить"));
    recoveryRow->addWidget(m_recoveryListen);
    recoveryRow->addWidget(m_recoveryPort);
    recoveryRow->addStretch(1);
    recoveryRow->addWidget(m_recoverySave);
    recoveryLayout->addLayout(recoveryRow);
    m_recoveryNote = note(QString());
    recoveryLayout->addWidget(m_recoveryNote);
    layout->addWidget(recovery);
    connect(m_recoverySave, &QPushButton::clicked, this, &StorageTab::saveRecoveryListener);
    m_recoveryListen->setEnabled(m_connection->canManageMachine());
    m_recoveryPort->setEnabled(m_connection->canManageMachine());
    m_recoverySave->setEnabled(m_connection->canManageMachine());
    connect(imagesBrowse, &QPushButton::clicked, this, [this] {
        const QString dir = QFileDialog::getExistingDirectory(this, QStringLiteral("Папка хранилища образов"),
                                                              m_imageDir->text().isEmpty() ? m_imageDir->placeholderText()
                                                                                           : m_imageDir->text());
        if (!dir.isEmpty())
            m_imageDir->setText(QDir::toNativeSeparators(dir));
    });
    connect(m_imageSave, &QPushButton::clicked, this, &StorageTab::saveImageDir);
    imagesBrowse->setEnabled(m_connection->canManageMachine());
    m_imageDir->setReadOnly(!m_connection->canManageMachine());
    m_imageSave->setEnabled(m_connection->canManageMachine());

    auto *transfer = new QGroupBox(QStringLiteral("Экспорт и импорт"));
    auto *transferLayout = new QHBoxLayout(transfer);
    auto *exportButton = new QPushButton(QStringLiteral("Экспорт…"));
    auto *importButton = new QPushButton(QStringLiteral("Импорт…"));
    transferLayout->addWidget(exportButton);
    transferLayout->addWidget(importButton);
    transferLayout->addStretch(1);
    layout->addWidget(transfer);
    m_status = new QLabel;
    m_status->setWordWrap(true);
    layout->addWidget(m_status);
    layout->addStretch(1);

    connect(m_user, &QRadioButton::toggled, this, &StorageTab::updateButtons);
    connect(m_system, &QRadioButton::toggled, this, &StorageTab::updateButtons);
    connect(m_apply, &QPushButton::clicked, this, &StorageTab::askAndSwitch);
    connect(exportButton, &QPushButton::clicked, this, &StorageTab::chooseExport);
    connect(importButton, &QPushButton::clicked, this, &StorageTab::chooseImport);
    updateButtons();
    // Окно могли открыть до подключения к ядру: данные читаются заново, когда связь появилась.
    connect(connection, &CoreConnection::stateChanged, this, [this] {
        if (m_connection->isConnected())
            reload();
    });
    reload();
}

void StorageTab::reloadImageDir()
{
    m_connection->get(QStringLiteral("/settings"), this, [this](const ApiResult &result) {
        if (result.ok) {
            const QJsonObject images = result.object().value(QStringLiteral("images")).toObject();
            m_imageDir->setText(images.value(QStringLiteral("directory")).toString());
            m_isoDir->setText(images.value(QStringLiteral("iso_directory")).toString());
        }
    });
    m_connection->get(QStringLiteral("/partitions/agents"), this, [this](const ApiResult &result) {
        if (result.ok)
            showRecoveryListener(result.object().value(QStringLiteral("listener")).toObject());
    });
    m_connection->request("GET", QStringLiteral("/clone/images/store"), QJsonValue(),
                          {{QStringLiteral("items"), QStringLiteral("false")}}, this, [this](const ApiResult &result) {
        if (!result.ok)
            return;
        const QString dir = QDir::toNativeSeparators(result.object().value(QStringLiteral("directory")).toString());
        if (m_imageDir->text().isEmpty())
            m_imageDir->setPlaceholderText(dir);
        m_isoDir->setPlaceholderText(
            QDir::toNativeSeparators(result.object().value(QStringLiteral("iso_directory")).toString()));
        m_imageNote->setText(QStringLiteral("Сейчас: %1. Пустое поле - папка images в каталоге данных ядра. Окна "
                                            "сохраняют образы сюда по умолчанию, консоль DNO Recovery на хосте "
                                            "показывает образы этой папки и вложенных папок. Файлы .iso из папки "
                                            "образов ISO (пусто - вложенная папка iso) консоль предлагает для "
                                            "установки системы по сети.%2")
                                 .arg(dir, m_connection->canManageMachine()
                                               ? QString()
                                               : QStringLiteral(" Менять папку может только администратор.")));
    });
}

void StorageTab::saveImageDir()
{
    const QJsonObject body{{QStringLiteral("images"),
                            QJsonObject{{QStringLiteral("directory"), m_imageDir->text().trimmed()},
                                        {QStringLiteral("iso_directory"), m_isoDir->text().trimmed()}}}};
    m_connection->request("PATCH", QStringLiteral("/settings"), body, {}, this, [this](const ApiResult &result) {
        showStatus(result.ok ? QStringLiteral("Папка хранилища образов сохранена") : result.message, !result.ok);
        if (result.ok)
            reloadImageDir();
    });
}

void StorageTab::showRecoveryListener(const QJsonObject &listener)
{
    if (listener.isEmpty()) {
        m_recoveryNote->setText(QStringLiteral("Ядро не сообщило состояние приёма подключений."));
        return;
    }
    m_recoveryListen->setChecked(listener.value(QStringLiteral("enabled")).toBool(true));
    m_recoveryPort->setValue(listener.value(QStringLiteral("listen_port")).toInt(8810));
    QString state;
    if (listener.value(QStringLiteral("running")).toBool())
        state = QStringLiteral("Принимает подключения на порту %1.").arg(listener.value(QStringLiteral("port")).toInt());
    else if (!listener.value(QStringLiteral("error")).toString().isEmpty())
        state = listener.value(QStringLiteral("error")).toString();
    else
        state = QStringLiteral("Не принимает подключения.");
    const int suggested = listener.value(QStringLiteral("suggested_port")).toInt();
    if (suggested > 0)
        state += QStringLiteral(" Свободен порт %1.").arg(suggested);
    m_recoveryNote->setText(state + QStringLiteral(
        " Recovery, загруженный на хосте вручную, сам подключается к ядру по адресу и порту из профиля на ESP "
        "и с консоли берёт образы разделов и ISO из хранилища. Удалённой работой с хостом по-прежнему "
        "руководит оператор в окне «Рекавери». Порт должен совпадать с портом в профиле Recovery "
        "(после смены порта обновите профиль массовой установкой).%1")
                                .arg(m_connection->canManageMachine()
                                         ? QString()
                                         : QStringLiteral(" Менять приём может только администратор.")));
}

void StorageTab::saveRecoveryListener()
{
    const QJsonObject body{{QStringLiteral("recovery"),
                            QJsonObject{{QStringLiteral("listen_enabled"), m_recoveryListen->isChecked()},
                                        {QStringLiteral("listen_port"), m_recoveryPort->value()}}}};
    m_connection->request("PATCH", QStringLiteral("/settings"), body, {}, this, [this](const ApiResult &result) {
        showStatus(result.ok ? QStringLiteral("Приём подключений DNO Recovery сохранён") : result.message, !result.ok);
        if (!result.ok)
            return;
        // Слушатель перезапускается в фоне: состояние читается чуть позже.
        QTimer::singleShot(1500, this, [this] {
            m_connection->get(QStringLiteral("/partitions/agents"), this, [this](const ApiResult &state) {
                if (state.ok)
                    showRecoveryListener(state.object().value(QStringLiteral("listener")).toObject());
            });
        });
    });
}

void StorageTab::reload()
{
    reloadImageDir();
    m_connection->get(QStringLiteral("/storage"), this, [this](const ApiResult &result) {
        if (!result.ok) {
            showStatus(result.message, true);
            return;
        }
        if (!m_status->styleSheet().isEmpty())
            showStatus(QString(), false);  // прежняя ошибка (например, «Нет связи с ядром») больше не верна
        m_info = result.object();
        const bool system = m_info.value(QStringLiteral("kind")).toString() == QLatin1String("system");
        // Права есть у программы: ядро с пользовательскими данными их не имеет, а runtime пользователя в службе -
        // тем более. Решение принимает программа.
        const bool canSystem = m_info.value(QStringLiteral("can_use_system")).toBool() || isAdministrator();
        const QString kindText = paths::isPortable() ? QStringLiteral("переносная сборка, данные в папке программы")
                                 : system            ? QStringLiteral("системные данные")
                                                     : QStringLiteral("пользовательские данные");
        m_current->setText(QStringLiteral("Сейчас: %1\nБаза: %2 (%3)")
                               .arg(kindText,
                                    QDir::toNativeSeparators(m_info.value(QStringLiteral("database")).toString()),
                                    sizeText(qint64(m_info.value(QStringLiteral("size")).toDouble()))));
        m_user->setText(QStringLiteral("Пользовательские данные (%1)")
                            .arg(QDir::toNativeSeparators(m_info.value(QStringLiteral("user_dir")).toString())));
        m_system->setText(QStringLiteral("Системные данные (%1)")
                              .arg(QDir::toNativeSeparators(m_info.value(QStringLiteral("system_dir")).toString())));
        m_system->setEnabled(canSystem || system);
        m_rights->setText(canSystem ? QString()
                                    : QStringLiteral("Системные данные - только при запуске от имени администратора."));
        m_rights->setVisible(!canSystem);
        (system ? m_system : m_user)->setChecked(true);
        updateButtons();
    });
}

void StorageTab::updateButtons()
{
    const QString current = m_info.value(QStringLiteral("kind")).toString();
    const QString selected = m_system->isChecked() ? QStringLiteral("system") : QStringLiteral("user");
    m_apply->setEnabled(!current.isEmpty() && selected != current);
}

void StorageTab::askAndSwitch()
{
    const QString kind = m_system->isChecked() ? QStringLiteral("system") : QStringLiteral("user");
    QMessageBox box(QMessageBox::Question, QStringLiteral("Место хранения"),
                    QStringLiteral("Перенести текущие данные в выбранное хранилище?\n\n"
                                   "«Скопировать» - текущие хосты, задачи и настройки будут скопированы.\n"
                                   "«Не копировать» - программа откроет данные выбранного хранилища как есть.\n\n"
                                   "Программа перезапустится."),
                    QMessageBox::NoButton, this);
    QPushButton *copy = box.addButton(QStringLiteral("Скопировать"), QMessageBox::AcceptRole);
    QPushButton *keep = box.addButton(QStringLiteral("Не копировать"), QMessageBox::ActionRole);
    box.addButton(QStringLiteral("Отмена"), QMessageBox::RejectRole);
    box.exec();
    if (box.clickedButton() == copy)
        switchStorage(kind, QStringLiteral("copy"));
    else if (box.clickedButton() == keep)
        switchStorage(kind, QStringLiteral("none"));
}

void StorageTab::switchToSystemLocally(const QString &transfer)
{
    const auto finishSwitch = [this] {
        QString error;
        if (!writeStorageChoice(QStringLiteral("system"), &error)) {
            showStatus(error, true);
            return;
        }
        showStatus(QStringLiteral("Место хранения переключено, программа перезапускается…"), false);
        emit restartRequested();
    };
    if (transfer == QLatin1String("none")) {
        finishSwitch();
        return;
    }
    // Перенос данных пользователя в системное хранилище: одноразовый запуск ядра с правами программы
    // (отсутствующее переносится, существующее в системных данных остаётся).
    const CoreLauncher launcher{QString()};
    QStringList command = launcher.command();
    if (command.isEmpty()) {
        showStatus(QStringLiteral("Не найден исполняемый файл ядра"), true);
        return;
    }
    showStatus(QStringLiteral("Перенос данных в системное хранилище…"), false);
    auto *process = new QProcess(this);
    process->setProcessChannelMode(QProcess::MergedChannels);
    process->setWorkingDirectory(launcher.workingDirectory());
    connect(process, &QProcess::errorOccurred, process, [this, process](QProcess::ProcessError code) {
        if (code != QProcess::FailedToStart)
            return;
        showStatus(QStringLiteral("Не удалось запустить ядро для переноса данных"), true);
        process->deleteLater();
    });
    connect(process, &QProcess::finished, process, [this, process, finishSwitch](int code, QProcess::ExitStatus status) {
        const QString output = QString::fromUtf8(process->readAll()).trimmed();
        process->deleteLater();
        if (status != QProcess::NormalExit || code != 0) {
            showStatus(output.isEmpty() ? QStringLiteral("Перенос данных не выполнен (код %1)").arg(code) : output, true);
            return;
        }
        finishSwitch();
    });
    const QString program = command.takeFirst();
    command << QStringLiteral("--storage") << QStringLiteral("system") << QStringLiteral("--import-from")
            << m_info.value(QStringLiteral("user_dir")).toString();
#ifdef Q_OS_LINUX
    // Файловая личность GUI-потока - пользователь; ядро должно писать в системный каталог от root.
    sessionuser::RootFsScope rootScope;
#endif
    process->start(program, command);
}

void StorageTab::switchStorage(const QString &kind, const QString &transfer)
{
    if (kind == QLatin1String("system") && !m_info.value(QStringLiteral("can_use_system")).toBool() && isAdministrator()) {
        switchToSystemLocally(transfer);
        return;
    }
    showStatus(QStringLiteral("Переключение…"), false);
    m_connection->request(QByteArrayLiteral("PUT"), QStringLiteral("/storage/mode"),
                          QJsonObject{{QStringLiteral("kind"), kind}, {QStringLiteral("transfer"), transfer}}, {}, this,
                          [this, kind](const ApiResult &result) {
                              if (result.ok) {
                                  showStatus(QStringLiteral("Место хранения переключено, программа перезапускается…"), false);
                                  return;
                              }
                              if (result.code == QLatin1String("conflict")) {
                                  if (QMessageBox::question(this, QStringLiteral("Место хранения"),
                                                            QStringLiteral("В выбранном хранилище уже есть данные. Заменить их текущими?"))
                                      == QMessageBox::Yes)
                                      switchStorage(kind, QStringLiteral("replace"));
                                  else
                                      showStatus(QString(), false);
                                  return;
                              }
                              showStatus(result.message, true);
                          });
}

void StorageTab::chooseExport()
{
    QString password;
    if (!askExportPassword(this, &password))
        return;
    const QString path = QFileDialog::getSaveFileName(this, QStringLiteral("Экспорт данных"),
                                                      QDir::homePath() + QStringLiteral("/dno-tool-data.dnodata"),
                                                      QStringLiteral("Данные DNO Tool (*.dnodata)"));
    if (!path.isEmpty())
        exportTo(path, password);
}

void StorageTab::exportTo(const QString &path, const QString &password)
{
    showStatus(QStringLiteral("Экспорт…"), false);
    m_connection->request(QByteArrayLiteral("POST"), QStringLiteral("/storage/export"),
                          QJsonObject{{QStringLiteral("password"), password}}, {}, this, [this, path](const ApiResult &result) {
                              if (!result.ok) {
                                  showStatus(result.message, true);
                                  emit finished(false, result.message);
                                  return;
                              }
                              QSaveFile file(path);
                              const QByteArray content = QByteArray::fromBase64(
                                  result.object().value(QStringLiteral("content_base64")).toString().toLatin1());
                              if (!file.open(QIODevice::WriteOnly) || file.write(content) != content.size() || !file.commit()) {
                                  showStatus(QStringLiteral("Не удалось записать файл: %1").arg(file.errorString()), true);
                                  emit finished(false, file.errorString());
                                  return;
                              }
                              const QString text = QStringLiteral("Данные экспортированы: %1").arg(QDir::toNativeSeparators(path));
                              showStatus(text, false);
                              emit finished(true, text);
                          });
}

void StorageTab::chooseImport()
{
    const QString path = QFileDialog::getOpenFileName(this, QStringLiteral("Импорт данных"), QDir::homePath(),
                                                      QStringLiteral("Данные DNO Tool (*.dnodata);;Все файлы (*)"));
    if (path.isEmpty())
        return;
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        showStatus(file.errorString(), true);
        return;
    }
    const QString content = QString::fromLatin1(file.readAll().toBase64());
    m_connection->request(QByteArrayLiteral("POST"), QStringLiteral("/storage/import/preview"),
                          QJsonObject{{QStringLiteral("content_base64"), content}}, {}, this, [this, path](const ApiResult &result) {
                              if (!result.ok) {
                                  showStatus(result.message, true);
                                  return;
                              }
                              QString password;
                              const bool secrets = result.object().value(QStringLiteral("manifest")).toObject()
                                                       .value(QStringLiteral("secrets")).toBool();
                              if (secrets) {
                                  bool ok = false;
                                  password = QInputDialog::getText(this, QStringLiteral("Импорт данных"),
                                                                   QStringLiteral("Архив содержит пароли. Пароль экспорта:"),
                                                                   QLineEdit::Password, QString(), &ok);
                                  if (!ok)
                                      return;
                              }
                              if (QMessageBox::question(this, QStringLiteral("Импорт данных"),
                                                        QStringLiteral("Хосты, задачи и настройки будут заменены содержимым архива. Продолжить?"))
                                  != QMessageBox::Yes)
                                  return;
                              importFrom(path, password);
                          });
}

void StorageTab::importFrom(const QString &path, const QString &password)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        showStatus(file.errorString(), true);
        emit finished(false, file.errorString());
        return;
    }
    const QJsonObject modes{{QStringLiteral("settings"), QStringLiteral("replace")},
                            {QStringLiteral("hosts"), QStringLiteral("replace")},
                            {QStringLiteral("commands"), QStringLiteral("replace")},
                            {QStringLiteral("tools"), QStringLiteral("replace")}};
    showStatus(QStringLiteral("Импорт…"), false);
    m_connection->request(QByteArrayLiteral("POST"), QStringLiteral("/storage/import"),
                          QJsonObject{{QStringLiteral("content_base64"), QString::fromLatin1(file.readAll().toBase64())},
                                      {QStringLiteral("password"), password},
                                      {QStringLiteral("modes"), modes}},
                          {}, this, [this](const ApiResult &result) {
                              if (!result.ok) {
                                  showStatus(result.message, true);
                                  emit finished(false, result.message);
                                  return;
                              }
                              const QString text = QStringLiteral("Данные импортированы.\n%1").arg(reportText(result.object()));
                              showStatus(text, false);
                              emit finished(true, text);
                              reload();
                          });
}

void StorageTab::showStatus(const QString &text, bool error)
{
    m_status->setText(text);
    m_status->setStyleSheet(error ? QStringLiteral("color: #d9534f;") : QString());
}

// --- Служба ---------------------------------------------------------------------------

DaemonTab::DaemonTab(CoreConnection *connection, QWidget *parent) : QWidget(parent), m_connection(connection)
{
    auto *layout = new QVBoxLayout(this);
    m_status = new QLabel(QStringLiteral("Загрузка…"));
    m_path = new QLabel;
    m_path->setWordWrap(true);
    m_path->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_keys = new QLabel;
    m_keys->setTextFormat(Qt::RichText);
    m_core = new QLabel;
    m_core->setWordWrap(true);
    // Две группы: к чему подключена программа и управление системной службой ядра (кнопки относятся к службе).
    auto *connectionBox = new QGroupBox(QStringLiteral("Подключение программы"));
    auto *form = new QFormLayout(connectionBox);
    form->addRow(QStringLiteral("Программа подключена к:"), m_core);
    form->addRow(QStringLiteral("Программа:"), m_path);
    form->addRow(QStringLiteral("Ключи ядра:"), m_keys);
    layout->addWidget(connectionBox);
    auto *serviceBox = new QGroupBox(QStringLiteral("Служба ядра"));
    auto *serviceLayout = new QVBoxLayout(serviceBox);
    auto *serviceForm = new QFormLayout;
    serviceForm->addRow(QStringLiteral("Состояние службы:"), m_status);
    serviceLayout->addLayout(serviceForm);
    m_warning = note(QString());
    m_warning->setStyleSheet(QStringLiteral("color: #d9534f;"));
    m_warning->hide();
    serviceLayout->addWidget(m_warning);
    auto *buttons = new QHBoxLayout;
    m_install = new QPushButton(QStringLiteral("Установить службу"));
    m_uninstall = new QPushButton(QStringLiteral("Удалить службу"));
    m_start = new QPushButton(QStringLiteral("Запустить службу"));
    m_stop = new QPushButton(QStringLiteral("Остановить службу"));
    for (QPushButton *button : {m_install, m_uninstall, m_start, m_stop})
        buttons->addWidget(button);
    buttons->addStretch(1);
    serviceLayout->addLayout(buttons);
    m_autostart = new QCheckBox(QStringLiteral("Запускать при старте системы"));
    serviceLayout->addWidget(m_autostart);
    serviceLayout->addWidget(note(QStringLiteral("Служба - постоянно работающее ядро системных данных: веб-сервер, ноды и "
                                          "запись камер работают и без входа пользователя. Программа от имени "
                                          "администратора подключается к службе, а включённую (запуск при старте "
                                          "системы) запускает сама. Если служба не установлена или отключена, "
                                          "программа запускает ядро на время своей работы: его веб-сервер и ноды "
                                          "(на данных текущего режима, в том числе пользовательских) работают, пока "
                                          "открыта программа. Ключи SSH ядра - "
                                          "на вкладке «Ключи SSH» этого окна: у службы это хранилище ключей ядра.")));
    layout->addWidget(serviceBox);
    m_error = new QLabel;
    m_error->setWordWrap(true);
    m_error->setStyleSheet(QStringLiteral("color: #d9534f;"));
    layout->addWidget(m_error);
    layout->addStretch(1);

    connect(m_install, &QPushButton::clicked, this, [this] { run(QStringLiteral("install")); });
    connect(m_uninstall, &QPushButton::clicked, this, [this] {
        if (QMessageBox::question(this, QStringLiteral("Служба"), QStringLiteral("Удалить службу ядра?")) == QMessageBox::Yes)
            run(QStringLiteral("uninstall"));
    });
    connect(m_start, &QPushButton::clicked, this, [this] {
        m_connection->setPreferOwnCore(false);
        run(QStringLiteral("start"));
    });
    connect(m_stop, &QPushButton::clicked, this, [this] {
        // Остановленную включённую службу программа запустила бы снова при переподключении:
        // до нажатия «Запустить» она работает со своим ядром.
        if (m_state.value(QStringLiteral("autostart")).toBool()) {
            if (QMessageBox::question(this, QStringLiteral("Служба"),
                                      QStringLiteral("Служба запускается при старте системы. Остановить её до "
                                                     "перезагрузки? Программа продолжит работу со своим ядром.")) != QMessageBox::Yes)
                return;
            m_connection->setPreferOwnCore(true);
        }
        run(QStringLiteral("stop"));
    });
    connect(m_autostart, &QCheckBox::toggled, this, [this](bool on) {
        if (!m_loading)
            setAutostart(on);
    });
    connect(m_keys, &QLabel::linkActivated, this, [this] { emit openKeys(); });
    connect(connection, &CoreConnection::stateChanged, this, [this] {
        // Окно могли открыть до подключения: состояние службы и ключи читаются заново, когда связь появилась.
        if (m_connection->isConnected())
            reload();
        else
            showCoreMode();
    });
    connect(connection, &CoreConnection::eventReceived, this, [this](const QJsonObject &event) {
        const QString type = event.value(QStringLiteral("type")).toString();
        if (type == QLatin1String("daemon.state"))
            apply(event.value(QStringLiteral("data")).toObject());
        else if (type == QLatin1String("core_keys.changed"))
            loadKeys();
    });
    apply({});
    reload();
}

void DaemonTab::showCoreMode()
{
    const QString mode = m_connection->coreMode();
    if (!m_connection->isConnected())
        m_core->setText(QStringLiteral("нет связи с ядром"));
    else if (mode == QLatin1String("service"))
        m_core->setText(QStringLiteral("службе"));
    else if (mode == QLatin1String("owned"))
        m_core->setText(QStringLiteral("своему ядру (работает, пока открыта программа)"));
    else
        m_core->setText(QStringLiteral("ядру, запущенному отдельно"));
}

void DaemonTab::reload()
{
    showCoreMode();
    m_connection->get(QStringLiteral("/daemon"), this, [this](const ApiResult &result) {
        if (!result.ok) {
            m_error->setText(result.message);
            return;
        }
        m_error->clear();
        apply(result.object());
    });
    loadKeys();
}

void DaemonTab::loadKeys()
{
    // Источник один в обоих режимах (хранилище ядра или файлы ~/.ssh): его знает ядро.
    m_connection->get(QStringLiteral("/ssh/keys"), this, [this](const ApiResult &result) {
        const QJsonObject data = result.object();
        if (!result.ok) {
            m_keys->setText(QStringLiteral("недоступны"));
            return;
        }
        const QJsonArray keys = data.value(QStringLiteral("keys")).toArray();
        QString name;
        for (const QJsonValue &key : keys)
            if (key.toObject().value(QStringLiteral("is_default")).toBool())
                name = key.toObject().value(QStringLiteral("name")).toString();
        const QString where = data.value(QStringLiteral("core_store")).toBool() ? QStringLiteral("хранилище ядра")
                                                                                : QStringLiteral("файлы ~/.ssh");
        m_keys->setText(QStringLiteral("%1 (%2), по умолчанию %3 (<a href=\"keys\">Управление ключами</a>)")
                            .arg(keys.size())
                            .arg(where, name.isEmpty() ? QStringLiteral("не выбран") : name.toHtmlEscaped()));
    });
}

void DaemonTab::apply(const QJsonObject &state)
{
    if (!state.isEmpty())
        m_state = state;
    const bool installed = m_state.value(QStringLiteral("installed")).toBool();
    const bool running = m_state.value(QStringLiteral("running")).toBool();
    // Права есть у программы или она может их запросить (pkexec, UAC); ядро для этого не нужно.
    const bool manage = canControlCoreService() && !m_busy;
    QString text = !installed ? QStringLiteral("Не установлена")
                   : running  ? QStringLiteral("Запущена")
                              : QStringLiteral("Остановлена");
    if (running && m_state.contains(QStringLiteral("port")))
        text += QStringLiteral(" (порт %1, PID %2)").arg(m_state.value(QStringLiteral("port")).toInt())
                    .arg(m_state.value(QStringLiteral("pid")).toInt());
    m_status->setText(m_state.isEmpty() ? QStringLiteral("Загрузка…") : text);
    const QString serviceDir = m_state.value(QStringLiteral("program_dir")).toString();
    const QString thisDir = m_state.value(QStringLiteral("this_program")).toString();
    m_path->setText(QDir::toNativeSeparators(installed && !serviceDir.isEmpty() ? serviceDir : thisDir));
    const bool other = installed && !serviceDir.isEmpty() && !thisDir.isEmpty()
                       && QDir::cleanPath(serviceDir).compare(QDir::cleanPath(thisDir), Qt::CaseInsensitive) != 0;
    m_warning->setText(other ? QStringLiteral("Служба установлена из другой копии программы.") : QString());
    m_warning->setVisible(other);
    m_install->setEnabled(manage && !installed);
    m_uninstall->setEnabled(manage && installed && !m_state.value(QStringLiteral("service_mode")).toBool());
    m_start->setEnabled(manage && installed && !running);
    m_stop->setEnabled(manage && installed && running);
    m_loading = true;
    m_autostart->setChecked(m_state.value(QStringLiteral("autostart")).toBool());
    m_autostart->setEnabled(manage && installed);
    m_loading = false;
    const QString hint = isAdministrator() ? QString() : QStringLiteral("Потребуется подтверждение прав администратора");
    for (QWidget *widget : {static_cast<QWidget *>(m_install), static_cast<QWidget *>(m_uninstall),
                            static_cast<QWidget *>(m_start), static_cast<QWidget *>(m_stop),
                            static_cast<QWidget *>(m_autostart)})
        widget->setToolTip(hint);
    if (!canControlCoreService() && !m_state.isEmpty())
        m_error->setText(QStringLiteral("Управление службой недоступно: в системе нет средства запроса прав (pkexec)."));
}

void DaemonTab::run(const QString &action)
{
    m_error->clear();
    // Службой управляет сама программа: права есть у неё (а не у ядра), запрос прав - в её сеансе.
    setBusy(true);
    controlCoreService(this, action, [this](bool ok, const QString &error) {
        setBusy(false);
        if (!ok)
            m_error->setText(error);
        // Запуск и остановка идут без ожидания: состояние перечитывается через паузы.
        reload();
        QTimer::singleShot(1500, this, [this] { reload(); });
        QTimer::singleShot(4000, this, [this] { reload(); });
    });
}

void DaemonTab::setBusy(bool busy)
{
    m_busy = busy;
    if (busy) {
        for (QWidget *widget : {static_cast<QWidget *>(m_install), static_cast<QWidget *>(m_uninstall),
                                static_cast<QWidget *>(m_start), static_cast<QWidget *>(m_stop),
                                static_cast<QWidget *>(m_autostart)})
            widget->setEnabled(false);
    } else {
        apply({});
    }
}

void DaemonTab::setAutostart(bool enabled)
{
    run(enabled ? QStringLiteral("enable") : QStringLiteral("disable"));
}

} // namespace dno
