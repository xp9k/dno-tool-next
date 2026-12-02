#include "ui/main/hostfeatures.h"

#include "core/coreconnection.h"

#include <QDialog>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QJsonArray>
#include <QLineEdit>
#include <QPushButton>
#include <QUuid>
#include <QVBoxLayout>

namespace dno {

QString featureLabel(const QString &token)
{
    static const QHash<QString, QString> labels{
        {QStringLiteral("lock"), QStringLiteral("Блокировка")},
        {QStringLiteral("unlock"), QStringLiteral("Разблокировка")},
        {QStringLiteral("lock_input"), QStringLiteral("Блокировка ввода")},
        {QStringLiteral("unlock_input"), QStringLiteral("Разблокировка ввода")},
        {QStringLiteral("restart_service"), QStringLiteral("Перезапуск Veyon")},
        {QStringLiteral("logoff_webapi"), QStringLiteral("Выход пользователя (Veyon)")},
        {QStringLiteral("login"), QStringLiteral("Вход пользователя (Veyon)")},
        {QStringLiteral("login_ssh"), QStringLiteral("Вход пользователя (DBus)")},
        {QStringLiteral("website"), QStringLiteral("Открытие сайта")},
        {QStringLiteral("start_app"), QStringLiteral("Запуск приложения")},
        {QStringLiteral("message"), QStringLiteral("Сообщение")},
        {QStringLiteral("power_on"), QStringLiteral("Включение (WoL)")},
        {QStringLiteral("reboot"), QStringLiteral("Перезагрузка")},
        {QStringLiteral("powerdown"), QStringLiteral("Выключение")},
        {QStringLiteral("logoff"), QStringLiteral("Завершение сеанса")},
        {QStringLiteral("ssh_lock"), QStringLiteral("Блокировка экрана (SSH)")},
        {QStringLiteral("ssh_unlock"), QStringLiteral("Разблокировка экрана (SSH)")},
        {QStringLiteral("ssh_lock_input"), QStringLiteral("Блокировка ввода (SSH)")},
        {QStringLiteral("ssh_unlock_input"), QStringLiteral("Разблокировка ввода (SSH)")},
        {QStringLiteral("krfb_password"), QStringLiteral("Смена пароля VNC")},
        {QStringLiteral("krfb_restart"), QStringLiteral("Перезапуск VNC")},
    };
    return labels.value(token, token);
}

QString featureMood(const QString &token)
{
    static const QHash<QString, QString> moods{
        {QStringLiteral("lock"), QStringLiteral("lock")},
        {QStringLiteral("lock_input"), QStringLiteral("lock")},
        {QStringLiteral("ssh_lock"), QStringLiteral("lock")},
        {QStringLiteral("ssh_lock_input"), QStringLiteral("lock")},
        {QStringLiteral("powerdown"), QStringLiteral("power")},
        {QStringLiteral("reboot"), QStringLiteral("power")},
        {QStringLiteral("logoff"), QStringLiteral("power")},
        {QStringLiteral("logoff_webapi"), QStringLiteral("power")},
        {QStringLiteral("power_on"), QStringLiteral("wake")},
        {QStringLiteral("krfb_password"), QStringLiteral("lock")},
        {QStringLiteral("krfb_restart"), QStringLiteral("wake")},
    };
    return moods.value(token);
}

QString pluralErrors(int count)
{
    const int mod100 = count % 100;
    const int mod10 = count % 10;
    if (mod100 >= 11 && mod100 <= 14)
        return QStringLiteral("ошибок");
    if (mod10 == 1)
        return QStringLiteral("ошибка");
    if (mod10 >= 2 && mod10 <= 4)
        return QStringLiteral("ошибки");
    return QStringLiteral("ошибок");
}

BatchStatus::Message BatchStatus::record(bool ok, const QString &error, const QString &detail)
{
    ++m_done;
    if (ok) {
        ++m_ok;
    } else {
        ++m_fail;
        if (!error.isEmpty())
            m_lastError = error;
        if (!detail.isEmpty())
            m_lastDetail = detail;
    }
    return message();
}

BatchStatus::Message BatchStatus::message() const
{
    if (m_done < m_total) {
        return {QStringLiteral("⏳ %1: %2/%3 (✅%4 ❌%5)").arg(m_title).arg(m_done).arg(m_total).arg(m_ok).arg(m_fail),
                QStringLiteral("busy"), {}};
    }
    if (m_fail == 0)
        return {QStringLiteral("✅ %1: %2/%3").arg(m_title).arg(m_ok).arg(m_total), QStringLiteral("ok"), {}};
    QString text = QStringLiteral("⚠ %1: %2/%3 успешно, %4 %5")
                       .arg(m_title)
                       .arg(m_ok)
                       .arg(m_total)
                       .arg(m_fail)
                       .arg(pluralErrors(m_fail));
    if (!m_lastError.isEmpty())
        text += QStringLiteral(" - ") + m_lastError;
    return {text, QStringLiteral("error"), m_lastDetail};
}

std::optional<QJsonObject> promptFeatureArgs(QWidget *parent, const QString &token)
{
    if (token == QLatin1String("login") || token == QLatin1String("login_ssh")) {
        // Одинаковое окно для входа через Veyon и через SSH/DBus.
        QDialog dialog(parent);
        dialog.setWindowTitle(token == QLatin1String("login_ssh") ? QStringLiteral("Вход пользователя (SSH)")
                                                                   : QStringLiteral("Вход пользователя"));
        dialog.setMinimumWidth(320);
        auto *layout = new QVBoxLayout(&dialog);
        auto *form = new QFormLayout;
        auto *user = new QLineEdit;
        auto *password = new QLineEdit;
        password->setEchoMode(QLineEdit::Password);
        form->addRow(QStringLiteral("Имя пользователя:"), user);
        form->addRow(QStringLiteral("Пароль:"), password);
        layout->addLayout(form);
        auto *buttons = new QHBoxLayout;
        auto *ok = new QPushButton(QStringLiteral("OK"));
        auto *cancel = new QPushButton(QStringLiteral("Отмена"));
        buttons->addWidget(ok);
        buttons->addWidget(cancel);
        layout->addLayout(buttons);
        QObject::connect(ok, &QPushButton::clicked, &dialog, &QDialog::accept);
        QObject::connect(cancel, &QPushButton::clicked, &dialog, &QDialog::reject);
        if (dialog.exec() != QDialog::Accepted)
            return std::nullopt;
        return QJsonObject{{QStringLiteral("username"), user->text().trimmed()},
                           {QStringLiteral("password"), password->text()}};
    }
    bool ok = false;
    if (token == QLatin1String("website")) {
        const QString url = QInputDialog::getText(parent, QStringLiteral("Открыть сайт"), QStringLiteral("URL:"),
                                                  QLineEdit::Normal, QStringLiteral("https://"), &ok);
        if (!ok || url.trimmed().isEmpty())
            return std::nullopt;
        return QJsonObject{{QStringLiteral("url"), url.trimmed()}};
    }
    if (token == QLatin1String("start_app")) {
        const QString command = QInputDialog::getText(parent, QStringLiteral("Запустить программу"),
                                                      QStringLiteral("Командная строка:"), QLineEdit::Normal, QString(),
                                                      &ok);
        if (!ok || command.trimmed().isEmpty())
            return std::nullopt;
        return QJsonObject{{QStringLiteral("command"), command.trimmed()}};
    }
    if (token == QLatin1String("message")) {
        const QString text = QInputDialog::getMultiLineText(parent, QStringLiteral("Отправить сообщение"),
                                                            QStringLiteral("Текст сообщения:"), QString(), &ok);
        if (!ok || text.trimmed().isEmpty())
            return std::nullopt;
        return QJsonObject{{QStringLiteral("text"), text.trimmed()}};
    }
    return QJsonObject();
}

FeatureRunner::FeatureRunner(CoreConnection *connection, Report report, QObject *parent)
    : QObject(parent), m_connection(connection), m_report(std::move(report))
{
}

void FeatureRunner::report(const Batch &batch, const QString &text, const QString &state, const QString &hint)
{
    m_report(text, state, hint, batch.mood);
    if (batch.notify)
        batch.notify(text, state, hint, batch.mood);
}

void FeatureRunner::run(const QString &token, const QStringList &iids, const QJsonObject &args, bool single,
                        const QString &address, int shownTotal, Report notify)
{
    if (iids.isEmpty() || !m_connection)
        return;
    const QString batchId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    Batch batch;
    batch.token = token;
    batch.label = featureLabel(token);
    batch.mood = featureMood(token);
    batch.single = single;
    batch.address = address;
    batch.status = BatchStatus(int(iids.size()), batch.label);
    batch.notify = std::move(notify);
    if (single)
        report(batch, QStringLiteral("⏳ %1: %2…").arg(batch.label, address), QStringLiteral("busy"));
    else
        report(batch, QStringLiteral("⏳ %1: 0/%2…").arg(batch.label).arg(shownTotal >= 0 ? shownTotal : iids.size()),
               QStringLiteral("busy"));
    m_batches.insert(batchId, batch);
    const QJsonObject body{{QStringLiteral("feature"), token},
                           {QStringLiteral("iids"), QJsonArray::fromStringList(iids)},
                           {QStringLiteral("args"), args},
                           {QStringLiteral("batch_id"), batchId}};
    m_connection->request(QByteArrayLiteral("POST"), QStringLiteral("/features/run"), body, {}, this,
                          [this, batchId](const ApiResult &result) {
                              auto it = m_batches.find(batchId);
                              if (it == m_batches.end())
                                  return;
                              if (!result.ok) {
                                  const QString text = it->single
                                                           ? QStringLiteral("❌ %1: %2 - %3").arg(it->label, it->address,
                                                                                                  result.message)
                                                           : QStringLiteral("❌ %1: %2").arg(it->label, result.message);
                                  report(*it, text, QStringLiteral("error"));
                                  m_batches.erase(it);
                                  return;
                              }
                              // Часть хостов могла пропасть из списка: итог считается по запущенным.
                              // Итоги могли прийти раньше ответа: счётчики не сбрасываются.
                              const int total = result.object().value(QStringLiteral("total")).toInt();
                              if (total > 0 && !it->single) {
                                  it->status.setTotal(total);
                                  if (it->status.started() && it->status.finished()) {
                                      const BatchStatus::Message message = it->status.message();
                                      report(*it, message.text, message.state, message.hint);
                                      m_batches.erase(it);
                                  }
                              }
                          });
}

void FeatureRunner::handleEvent(const QJsonObject &data)
{
    if (data.value(QStringLiteral("client_id")).toString() != m_connection->clientId())
        return;
    auto it = m_batches.find(data.value(QStringLiteral("batch_id")).toString());
    if (it == m_batches.end())
        return;
    const bool ok = data.value(QStringLiteral("ok")).toBool();
    const QString error = data.value(QStringLiteral("error")).toString();
    const QString detail = data.value(QStringLiteral("detail")).toString();
    if (it->single) {
        const QString host = data.value(QStringLiteral("host")).toString();
        if (ok)
            report(*it, QStringLiteral("✅ %1: %2").arg(it->label, host), QStringLiteral("ok"));
        else
            report(*it, QStringLiteral("❌ %1: %2 - %3").arg(it->label, host, error.isEmpty() ? QStringLiteral("ошибка") : error),
                   QStringLiteral("error"), detail);
        m_batches.erase(it);
        return;
    }
    const BatchStatus::Message message = it->status.record(ok, error, detail);
    report(*it, message.text, message.state, message.hint);
    if (it->status.finished())
        m_batches.erase(it);
}

} // namespace dno
