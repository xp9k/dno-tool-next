#include "ui/tools/recoveryinstall.h"

#include "core/coreconnection.h"
#include "protocol/recovery.h"
#include "ui/common/hintlabel.h"
#include "ui/common/icons.h"
#include "ui/common/recoverystate.h"
#include "ui/main/devicetree.h"

#include <QApplication>
#include <QCloseEvent>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSplitter>
#include <QTimer>
#include <QUuid>
#include <QVBoxLayout>

namespace dno {

RecoveryInstallDialog::RecoveryInstallDialog(CoreConnection *connection, const QJsonArray &tree, QWidget *parent)
    : QDialog(parent), m_connection(connection)
{
    setWindowFlags(Qt::Widget);
    setAttribute(Qt::WA_Moved);
    setWindowTitle(QStringLiteral("Рекавери. Массовая установка"));
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    auto *hint = new HintLabel(QStringLiteral(
        "Отметьте хосты или папки и проверьте разделы EFI. Для штатного образа нужен один подключённый "
        "раздел EFI с ФС FAT, место для образа и ещё 8 МиБ. Установка сохранит предыдущую версию. "
        "DNO Recovery появится в меню UEFI. Новые пункты добавляются в конец списка загрузки."));
    hint->setWordWrap(true);
    layout->addWidget(hint);
    auto *row = new QHBoxLayout;
    auto *search = new QLineEdit;
    search->setPlaceholderText(QStringLiteral("Поиск хоста"));
    search->setClearButtonEnabled(true);
    row->addWidget(search, 1);
    m_check = new QPushButton(icons::icon(QStringLiteral("scan_analyze")), QStringLiteral("Проверить хосты"));
    m_install = new QPushButton(icons::icon(QStringLiteral("recovery")), QStringLiteral("Установить…"));
    m_check->setObjectName(QStringLiteral("recoveryCheck"));
    m_install->setObjectName(QStringLiteral("recoveryInstall"));
    row->addWidget(m_check);
    row->addWidget(m_install);
    layout->addLayout(row);
    // Пароль консоли: нужен только при ручной загрузке Recovery (меню UEFI), вход оператора его не спрашивает.
    auto *passwordRow = new QHBoxLayout;
    passwordRow->addWidget(new QLabel(QStringLiteral("Пароль консоли:")));
    m_password = new QLineEdit;
    m_password->setObjectName(QStringLiteral("recoveryPassword"));
    m_password->setEchoMode(QLineEdit::Password);
    m_password->setPlaceholderText(QStringLiteral("Без пароля"));
    passwordRow->addWidget(m_password, 1);
    passwordRow->addWidget(new QLabel(QStringLiteral("Повтор:")));
    m_repeat = new QLineEdit;
    m_repeat->setObjectName(QStringLiteral("recoveryPasswordRepeat"));
    m_repeat->setEchoMode(QLineEdit::Password);
    passwordRow->addWidget(m_repeat, 1);
    layout->addLayout(passwordRow);
    layout->addWidget(new HintLabel(QStringLiteral(
        "Пароль спрашивает консоль Recovery, загруженного на хосте вручную (меню загрузки UEFI); загрузка по запросу "
        "оператора и пустой пароль его не спрашивают. Пароль записывается в recovery.conf хостов хэшем при установке. "
        "Изменённый пароль сохраняется перед проверкой, хосты с прежним паролем получают «Обновить настройки и UEFI».")));
    auto *split = new QSplitter(Qt::Vertical);
    m_tree = new DeviceTreeView;
    m_tree->setReadOnly(true);
    m_tree->loadSnapshot(tree);
    m_tree->setHeaderHidden(false);
    m_tree->setAlternatingRowColors(true);
    m_tree->treeModel()->setHorizontalHeaderLabels({QStringLiteral("Хост"), QStringLiteral("Раздел EFI и ФС"),
        QStringLiteral("Свободно / нужно"), QStringLiteral("Состояние")});
    m_tree->setColumnWidth(Host, 280);
    m_tree->setColumnWidth(Esp, 190);
    m_tree->setColumnWidth(Space, 165);
    m_tree->header()->setStretchLastSection(true);
    split->addWidget(m_tree);
    m_log = new QPlainTextEdit;
    m_log->setReadOnly(true);
    m_log->setPlaceholderText(QStringLiteral("Журнал проверки и установки"));
    split->addWidget(m_log);
    split->setStretchFactor(0, 4);
    split->setStretchFactor(1, 1);
    layout->addWidget(split, 1);
    m_status = new QLabel(this);
    layout->addWidget(m_status);
    connect(search, &QLineEdit::textChanged, m_tree, &DeviceTreeView::applyFilter);
    connect(m_tree, &DeviceTreeView::checkedChanged, this, &RecoveryInstallDialog::updateButtons);
    connect(m_check, &QPushButton::clicked, this, [this] { start(false); });
    connect(m_install, &QPushButton::clicked, this, [this] { start(true); });
    connect(m_password, &QLineEdit::textEdited, this, &RecoveryInstallDialog::updateButtons);
    connect(m_repeat, &QLineEdit::textEdited, this, &RecoveryInstallDialog::updateButtons);
    connect(connection, &CoreConnection::stateChanged, this, [this](CoreConnection::State state) {
        if (state != CoreConnection::State::Connected)
            connectionLost();
    });
    connect(connection, &CoreConnection::resyncRequired, this, &RecoveryInstallDialog::connectionLost);
    updateButtons();
    loadPassword();
}

void RecoveryInstallDialog::loadPassword()
{
    m_connection->get(QStringLiteral("/partitions/agents"), this, [this](const ApiResult &result) {
        if (!result.ok)
            return;
        // Хосты в DNO Recovery или режиме обслуживания: их состояние - в колонке «Состояние».
        for (const QJsonValue &item : result.object().value(QStringLiteral("items")).toArray())
            showAgent(item.toObject());
        const bool manage = m_connection->canManageMachine();
        m_password->setReadOnly(!manage);
        m_repeat->setReadOnly(!manage);
        if (!manage)
            m_password->setToolTip(QStringLiteral("Менять пароль может только администратор"));
        if (passwordModified())
            return;
        // Сохранённый пароль ядро не отдаёт: маска, которую ядро понимает как «оставить прежний».
        const QString shown = result.object().value(QStringLiteral("console_password")).toBool()
                                  ? QStringLiteral("********") : QString();
        m_password->setText(shown);
        m_repeat->setText(shown);
    });
}

bool RecoveryInstallDialog::passwordModified() const
{
    return m_password->isModified() || m_repeat->isModified();
}

QStringList RecoveryInstallDialog::selected(bool eligibleOnly) const
{
    QStringList hosts;
    for (const auto &host : m_tree->checkedHosts()) {
        if (!host.iid.isEmpty() && nodeOfRef(host.iid).isEmpty() && (!eligibleOnly || m_targets.contains(host.iid)))
            hosts.append(host.iid);
    }
    return hosts;
}

void RecoveryInstallDialog::updateButtons()
{
    const bool running = isRunning() || m_savingPassword;
    m_tree->setEnabled(!running);
    m_password->setEnabled(!running);
    m_repeat->setEnabled(!running);
    const int count = selected(false).size();
    const int ready = selected(true).size();
    m_check->setEnabled(!running && count > 0);
    // Новый пароль ещё не проверен на хостах: сначала проверка, затем установка.
    m_install->setEnabled(!running && ready > 0 && !passwordModified());
    if (m_savingPassword)
        m_status->setText(QStringLiteral("Сохранение пароля консоли..."));
    else if (!running && passwordModified())
        m_status->setText(QStringLiteral("Пароль консоли изменён. Нажмите «Проверить хосты»: пароль сохранится, "
                                         "хосты с прежним паролем будут готовы к обновлению."));
    else if (!running)
        m_status->setText(QStringLiteral("Отмечено %1. К установке готовы %2.").arg(count).arg(ready));
    else
        m_status->setText(QStringLiteral("%1. Завершено %2 из %3. Ошибок %4.")
            .arg(m_installing ? QStringLiteral("Установка") : QStringLiteral("Проверка"))
            .arg(m_total - m_pending.size() - m_active.size()).arg(m_total).arg(m_errors));
}

void RecoveryInstallDialog::setCell(const QString &iid, Column column, const QString &text)
{
    // Состояние передачи не меняет отметок хостов.
    const QSignalBlocker blocker(m_tree);
    auto *host = m_tree->hostItem(iid);
    auto *parent = host->parent() ? host->parent() : m_tree->treeModel()->invisibleRootItem();
    auto *cell = parent->child(host->row(), column);
    if (!cell) {
        cell = new QStandardItem;
        cell->setEditable(false);
        parent->setChild(host->row(), column, cell);
    }
    cell->setText(text);
    cell->setToolTip(text);
}

void RecoveryInstallDialog::start(bool install)
{
    if (isRunning() || m_savingPassword || selected(install).isEmpty())
        return;
    if (!passwordModified()) {
        run(install);
        return;
    }
    if (m_password->text() != m_repeat->text()) {
        QMessageBox::warning(this, windowTitle(), QStringLiteral("Пароль консоли и его повтор не совпадают."));
        return;
    }
    // Прежние итоги проверки сделаны со старым паролем: после сохранения хосты проверяются заново.
    m_savingPassword = true;
    updateButtons();
    const QJsonObject body{{QStringLiteral("recovery"),
                            QJsonObject{{QStringLiteral("console_password"), m_password->text()}}}};
    m_connection->request("PATCH", QStringLiteral("/settings"), body, {}, this, [this](const ApiResult &result) {
        m_savingPassword = false;
        if (!result.ok) {
            updateButtons();
            m_status->setText(QStringLiteral("Пароль консоли не сохранён: %1").arg(result.message));
            return;
        }
        m_password->setModified(false);
        m_repeat->setModified(false);
        m_log->appendPlainText(m_password->text().isEmpty() ? QStringLiteral("Пароль консоли Recovery снят.")
                                                            : QStringLiteral("Пароль консоли Recovery сохранён."));
        loadPassword();
        run(false);
    });
}

void RecoveryInstallDialog::run(bool install)
{
    const auto hosts = selected(install);
    if (isRunning() || hosts.isEmpty()) {
        updateButtons();
        return;
    }
    if (install) {
        QStringList names;
        for (const auto &iid : hosts)
            names.append(m_tree->hostItem(iid)->text() + (m_targets.value(iid).value(recovery::bootOnly).toBool()
                ? QStringLiteral(" (настройки и загрузка UEFI)") : QStringLiteral(" (образ и загрузка UEFI)")));
        QMessageBox box(QMessageBox::Question, windowTitle(),
            QStringLiteral("Обновить настройки и ключ ядра в recovery.conf, добавить DNO Recovery в меню UEFI и при необходимости записать образ? "
                           "Отключённые записи Recovery будут включены, недостающие добавлены в конец списка.\n"
                           "Хостов для установки %1 из %2 отмеченных. Перезагрузки не будет.")
                .arg(hosts.size()).arg(selected(false).size()), QMessageBox::Yes | QMessageBox::No, this);
        box.setDetailedText(names.join(QLatin1Char('\n')));
        box.setDefaultButton(QMessageBox::No);
        if (box.exec() != QMessageBox::Yes || hosts != selected(true))
            return;
    }
    m_installing = install;
    m_pending = hosts;
    m_total = hosts.size();
    m_errors = 0;
    for (const auto &iid : hosts) {
        if (!install) {
            m_targets.remove(iid);
            setCell(iid, Esp, {});
            setCell(iid, Space, {});
        }
        setCell(iid, State, QStringLiteral("В очереди"));
    }
    updateButtons();
    emit runningChanged();
    dispatch();
}

void RecoveryInstallDialog::dispatch()
{
    // Ограничиваем число одновременных передач образа. У каждого хоста свой запуск ядра.
    while (!m_pending.isEmpty() && m_active.size() < 4) {
        const auto iid = m_pending.takeFirst();
        const auto run = QUuid::createUuid().toString(QUuid::Id128);
        m_active.insert(run, iid);
        const auto action = m_installing ? recovery::Install : recovery::Status;
        QJsonObject body{{QStringLiteral("iid"), iid}, {QStringLiteral("run_id"), run},
                         {QStringLiteral("action"), recovery::commands.at(action)}};
        if (m_installing) {
            body.insert(QStringLiteral("confirm"), true);
            const auto target = m_targets.take(iid);
            body.insert(recovery::espPartuuid, target.value(recovery::espPartuuid));
            body.insert(recovery::bootOnly, target.value(recovery::bootOnly));
        }
        m_connection->request("POST", recovery::route, body, {}, this, [this, run](const ApiResult &result) {
            if (!result.ok && m_active.contains(run))
                finish(run, {{QStringLiteral("error"), result.message}});
        });
    }
}

void RecoveryInstallDialog::showAgent(const QJsonObject &agent)
{
    const QString iid = agent.value(QStringLiteral("iid")).toString();
    if (iid.isEmpty() || !m_tree->hostItem(iid) || m_active.values().contains(iid))
        return;
    const QString state = agent.value(QStringLiteral("state")).toString();
    const bool gone = state == QLatin1String("off") || state == QLatin1String("failed");
    setCell(iid, State, gone ? QString() : recoverystate::stateText(agent, {}));
}

void RecoveryInstallDialog::handleEvent(const QString &type, const QJsonObject &data)
{
    if (type == QLatin1String("partitions.agent")) {
        showAgent(data);
        return;
    }
    const auto run = data.value(QStringLiteral("run_id")).toString();
    const auto iid = m_active.value(run);
    if (iid.isEmpty() || data.value(QStringLiteral("iid")).toString() != iid
        || data.value(QStringLiteral("client_id")).toString() != m_connection->clientId())
        return;
    if (type == QLatin1String("partitions.state"))
        setCell(iid, State, data.value(QStringLiteral("phase")).toString());
    else if (type == QLatin1String("partitions.install")) {
        const auto total = data.value(QStringLiteral("total")).toInteger();
        if (total > 0)
            setCell(iid, State, QStringLiteral("Передача %1%").arg(100 * data.value(QStringLiteral("done")).toInteger() / total));
    } else if (type == QLatin1String("partitions.finished"))
        finish(run, data);
}

void RecoveryInstallDialog::finish(const QString &run, const QJsonObject &result)
{
    const auto iid = m_active.take(run);
    QString state;
    if (!result.value(QStringLiteral("ok")).toBool()) {
        ++m_errors;
        state = QStringLiteral("Ошибка. %1").arg(result.value(QStringLiteral("error")).toString());
    } else if (m_installing) {
        state = QStringLiteral("Установлено");
    } else {
        const auto target = recovery::Target::fromResult(result);
        constexpr qint64 mib = 1024 * 1024;
        setCell(iid, Esp, target.device + QLatin1Char(' ') + target.fstype);
        setCell(iid, Space, QStringLiteral("%1 / %2 МиБ").arg(target.free / mib).arg((target.required + mib - 1) / mib));
        if (target.eligible()) {
            m_targets.insert(iid, {{recovery::espPartuuid, target.partuuid}, {recovery::bootOnly, target.needsBootEntry}});
            state = target.needsBootEntry ? QStringLiteral("Обновить настройки и UEFI") : QStringLiteral("Готов к установке");
        } else if (target.current)
            state = QStringLiteral("Актуальная версия");
        else
            state = target.reason.isEmpty() ? QStringLiteral("Не удалось проверить ESP") : target.reason;
    }
    setCell(iid, State, state);
    m_log->appendPlainText(m_tree->hostItem(iid)->text() + QStringLiteral("  |  ") + state);
    for (const auto &note : result.value(QStringLiteral("notes")).toArray())
        m_log->appendPlainText(QStringLiteral("    ") + note.toString());
    updateButtons();
    if (isRunning())
        QTimer::singleShot(0, this, &RecoveryInstallDialog::dispatch);
    else {
        m_log->appendPlainText(QStringLiteral("%1 завершена. Хостов %2, ошибок %3.")
            .arg(m_installing ? QStringLiteral("Установка") : QStringLiteral("Проверка")).arg(m_total).arg(m_errors));
        emit runningChanged();
    }
}

void RecoveryInstallDialog::connectionLost()
{
    for (const auto &iid : m_targets.keys())
        setCell(iid, State, QStringLiteral("Повторите проверку"));
    m_targets.clear();
    for (const auto &iid : m_pending)
        setCell(iid, State, QStringLiteral("Не запущено"));
    for (const auto &iid : m_active)
        setCell(iid, State, QStringLiteral("Результат неизвестен"));
    m_pending.clear();
    m_active.clear();
    updateButtons();
    m_status->setText(QStringLiteral("Потеряна связь с ядром. Повторите проверку перед установкой."));
    emit runningChanged();
}

void RecoveryInstallDialog::closeEvent(QCloseEvent *event)
{
    if (isRunning() && !qApp->property("dnoQuitting").toBool()
        && QMessageBox::question(this, windowTitle(),
            QStringLiteral("Закрыть окно? Уже запущенные операции продолжатся в ядре. Остальные хосты будут пропущены."),
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes) {
        event->ignore();
        return;
    }
    m_pending.clear();
    event->accept();
}

} // namespace dno
