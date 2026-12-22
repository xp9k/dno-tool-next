#include "ui/tools/recoverylogs.h"

#include "core/coreconnection.h"
#include "ui/common/hintlabel.h"
#include "ui/common/recoverystate.h"
#include "ui/tools/clonemodel.h"

#include <QDateTime>
#include <QDialogButtonBox>
#include <QFontDatabase>
#include <QHeaderView>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QRegularExpression>
#include <QSignalBlocker>
#include <QSplitter>
#include <QTreeWidget>
#include <QVBoxLayout>

#include <algorithm>

namespace dno {

namespace {

// Что стоит за строкой: вид и данные (запись задания, имя журнала, номер версии, копия GRUB).
constexpr int KindRole = Qt::UserRole + 1;
constexpr int DataRole = Qt::UserRole + 2;
constexpr int SizeRole = Qt::UserRole + 3;
enum Kind { None, Job, Log, Previous, Grub };

// Файлы хоста ядро читает по SSH или по связи с Recovery: ответ приходит не сразу.
constexpr int HostReadMs = 150000;
constexpr int HostCleanMs = 220000;

QString str(const QJsonObject &object, const char *key)
{
    return object.value(QLatin1String(key)).toString();
}

// reason - почему строку нельзя отметить: флажка нет, причина в подсказке.
QTreeWidgetItem *makeRow(Kind kind, const QString &title, const QVariant &data, qint64 size, const QString &reason)
{
    auto *item = new QTreeWidgetItem({title, size >= 0 ? cloneSizeText(size) : QString()});
    item->setData(0, KindRole, kind);
    item->setData(0, DataRole, data);
    item->setData(0, SizeRole, qMax<qint64>(size, 0));
    item->setTextAlignment(1, Qt::AlignRight | Qt::AlignVCenter);
    item->setToolTip(0, reason.isEmpty() ? title : title + QLatin1Char('\n') + reason);
    if (reason.isEmpty())
        item->setCheckState(0, Qt::Unchecked);
    return item;
}

bool checkable(const QTreeWidgetItem *item)
{
    return item->data(0, Qt::CheckStateRole).isValid();
}

// Копия GRUB: «2026-12-18 12:00» -> «18.12.2026 12:00».
QString copyTime(const QString &value)
{
    const QDateTime when = QDateTime::fromString(value, QStringLiteral("yyyy-MM-dd HH:mm"));
    return when.isValid() ? when.toString(QStringLiteral("dd.MM.yyyy HH:mm")) : value;
}

} // namespace

RecoveryLogsDialog::RecoveryLogsDialog(CoreConnection *connection, const QString &iid, const QString &name, QWidget *parent)
    : QDialog(parent), m_connection(connection), m_iid(iid), m_name(name)
{
    setAttribute(Qt::WA_DeleteOnClose);
    setObjectName(QStringLiteral("recoveryLogs"));
    setWindowTitle(QStringLiteral("Журналы и копии DNO Recovery - %1").arg(name));
    resize(1060, 620);
    auto *layout = new QVBoxLayout(this);
    layout->addWidget(new HintLabel(QStringLiteral(
        "Задания - журналы, которые хранит сервер. Сеансы и копии лежат на хосте и читаются по SSH из системы или по "
        "связи с Recovery: журнал пишет каждый запуск Recovery, копию настроек GRUB - каждое их изменение.")));
    auto *split = new QSplitter(Qt::Horizontal);
    m_list = new QTreeWidget;
    m_list->setObjectName(QStringLiteral("logList"));
    m_list->setHeaderLabels({QStringLiteral("Журнал или копия"), QStringLiteral("Размер")});
    m_list->header()->setStretchLastSection(false);
    m_list->header()->setSectionResizeMode(0, QHeaderView::Stretch);
    m_list->header()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    const auto group = [this](const QString &title) {
        auto *item = new QTreeWidgetItem(m_list, {title});
        item->setFlags(Qt::ItemIsEnabled | Qt::ItemIsUserCheckable);
        item->setExpanded(true);
        return item;
    };
    m_jobs = group(QStringLiteral("Задания"));
    m_logs = group(QStringLiteral("Сеансы на хосте"));
    m_copies = group(QStringLiteral("Резервные копии на хосте"));
    m_text = new QPlainTextEdit;
    m_text->setObjectName(QStringLiteral("logText"));
    m_text->setReadOnly(true);
    // Длинные строки журнала переносятся по ширине окна: справа от списка их иначе не видно целиком.
    m_text->setLineWrapMode(QPlainTextEdit::WidgetWidth);
    m_text->setWordWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
    m_text->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    split->addWidget(m_list);
    split->addWidget(m_text);
    split->setStretchFactor(1, 1);
    split->setSizes({440, 620});
    layout->addWidget(split, 1);
    m_status = new HintLabel;
    m_status->setObjectName(QStringLiteral("logStatus"));
    layout->addWidget(m_status);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close);
    m_refresh = buttons->addButton(QStringLiteral("Обновить"), QDialogButtonBox::ActionRole);
    m_delete = buttons->addButton(QStringLiteral("Удалить отмеченное…"), QDialogButtonBox::ActionRole);
    m_delete->setObjectName(QStringLiteral("logDelete"));
    // Enter в списке не должен начинать удаление.
    m_refresh->setAutoDefault(false);
    m_delete->setAutoDefault(false);
    layout->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::close);
    connect(m_refresh, &QPushButton::clicked, this, [this] {
        m_errors.clear();
        reload();
    });
    connect(m_delete, &QPushButton::clicked, this, &RecoveryLogsDialog::removeChecked);
    connect(m_list, &QTreeWidget::itemChanged, this, &RecoveryLogsDialog::onChanged);
    connect(m_list, &QTreeWidget::currentItemChanged, this, &RecoveryLogsDialog::showItem);
    reload();
}

void RecoveryLogsDialog::reload()
{
    m_reading += 2;
    fill(m_jobs, {}, QStringLiteral("чтение…"));
    fill(m_logs, {}, QStringLiteral("чтение…"));
    fill(m_copies, {}, QStringLiteral("чтение…"));
    updateButtons();
    m_connection->request("GET", QStringLiteral("/partitions/jobs"), QJsonValue(), {{QStringLiteral("iid"), m_iid}}, this,
                          [this](const ApiResult &result) {
                              --m_reading;
                              applyJobs(result.object().value(QStringLiteral("items")).toArray(),
                                        result.ok ? QString() : result.message);
                          });
    m_connection->request("GET", QStringLiteral("/partitions/recovery-storage/%1").arg(m_iid), QJsonValue(), {}, this,
                          [this](const ApiResult &result) {
                              --m_reading;
                              applyStorage(result.object(), result.ok ? QString() : result.message);
                          }, HostReadMs);
}

void RecoveryLogsDialog::applyJobs(const QJsonArray &items, const QString &error)
{
    QList<QTreeWidgetItem *> rows;
    for (const QJsonValue &value : items) {
        const QJsonObject job = value.toObject();
        const QString when = QDateTime::fromSecsSinceEpoch(
            qint64(job.value(QStringLiteral("created")).toDouble())).toString(QStringLiteral("dd.MM.yyyy HH:mm"));
        auto *item = makeRow(Job, QStringLiteral("%1: %2").arg(when, recoverystate::jobStateText(str(job, "state"))), job, -1,
                             recoverystate::jobActive(str(job, "state")) ? QStringLiteral("Задание ещё выполняется") : QString());
        item->setToolTip(0, recoverystate::stateText({}, job));
        rows << item;
    }
    fill(m_jobs, rows, error.isEmpty() ? QStringLiteral("нет") : error);
    updateButtons();
}

void RecoveryLogsDialog::applyStorage(const QJsonObject &storage, const QString &error)
{
    m_cleanReason = str(storage, "clean_reason");
    QList<QTreeWidgetItem *> logs;
    for (const QJsonValue &value : storage.value(QStringLiteral("logs")).toArray()) {
        const QJsonObject entry = value.toObject();
        const bool current = entry.value(QStringLiteral("current")).toBool();
        logs << makeRow(Log, logTitle(str(entry, "name")) + (current ? QStringLiteral(" (идёт)") : QString()),
                        str(entry, "name"), entry.value(QStringLiteral("size")).toInteger(),
                        current ? QStringLiteral("Журнал этого сеанса ещё пишется") : m_cleanReason);
    }
    QList<QTreeWidgetItem *> copies;
    const QJsonObject previous = storage.value(QStringLiteral("previous")).toObject();
    if (!previous.isEmpty())
        copies << makeRow(Previous, QStringLiteral("Предыдущая версия DNO Recovery"), str(previous, "id"),
                          previous.value(QStringLiteral("size")).toInteger(), m_cleanReason);
    for (const QJsonValue &value : storage.value(QStringLiteral("grub")).toArray()) {
        const QJsonObject copy = value.toObject();
        copies << makeRow(Grub, QStringLiteral("GRUB, %1: %2").arg(copyTime(str(copy, "time")), str(copy, "title")), copy,
                          copy.value(QStringLiteral("size")).toInteger(), m_cleanReason);
    }
    const QString espReason = str(storage, "esp_reason");
    const QString grubReason = str(storage, "grub_reason");
    fill(m_logs, logs, !error.isEmpty() ? error : espReason.isEmpty() ? QStringLiteral("нет") : espReason);
    fill(m_copies, copies, !error.isEmpty() ? error : grubReason.isEmpty() ? QStringLiteral("нет") : grubReason);
    updateButtons();
}

void RecoveryLogsDialog::fill(QTreeWidgetItem *group, const QList<QTreeWidgetItem *> &rows, const QString &empty)
{
    const QTreeWidgetItem *current = m_list->currentItem();
    const bool shown = current && current->parent() == group;
    {
        const QSignalBlocker blocker(m_list);
        qDeleteAll(group->takeChildren());
        group->addChildren(rows);
        if (rows.isEmpty()) {
            auto *none = new QTreeWidgetItem(group, {empty});
            none->setFlags(Qt::ItemIsEnabled);
            none->setToolTip(0, empty);
            none->setFirstColumnSpanned(true);
        }
        const bool any = std::any_of(rows.begin(), rows.end(), checkable);
        group->setData(0, Qt::CheckStateRole, any ? QVariant(Qt::Unchecked) : QVariant());
        if (shown)
            m_list->setCurrentItem(nullptr);
    }
    if (shown) {
        ++m_shown;
        m_text->clear();
    }
}

void RecoveryLogsDialog::onChanged(QTreeWidgetItem *item)
{
    const QSignalBlocker blocker(m_list);
    if (!item->parent()) {
        for (int i = 0; i < item->childCount(); ++i) {
            if (checkable(item->child(i)))
                item->child(i)->setCheckState(0, item->checkState(0));
        }
    } else {
        QTreeWidgetItem *group = item->parent();
        int checked = 0;
        int total = 0;
        for (int i = 0; i < group->childCount(); ++i) {
            if (!checkable(group->child(i)))
                continue;
            ++total;
            checked += group->child(i)->checkState(0) == Qt::Checked;
        }
        if (total)
            group->setCheckState(0, !checked ? Qt::Unchecked : checked == total ? Qt::Checked : Qt::PartiallyChecked);
    }
    updateButtons();
}

RecoveryLogsDialog::Selection RecoveryLogsDialog::selection() const
{
    Selection out;
    for (QTreeWidgetItem *group : {m_jobs, m_logs, m_copies}) {
        for (int i = 0; i < group->childCount(); ++i) {
            const QTreeWidgetItem *item = group->child(i);
            if (!checkable(item) || item->checkState(0) != Qt::Checked)
                continue;
            const QVariant data = item->data(0, DataRole);
            out.size += item->data(0, SizeRole).toLongLong();
            switch (item->data(0, KindRole).toInt()) {
            case Job:
                out.jobs << str(data.toJsonObject(), "id");
                break;
            case Log:
                out.logs << data.toString();
                break;
            case Previous:
                out.previous = data.toString();
                break;
            case Grub: {
                const QJsonObject copy = data.toJsonObject();
                out.grub << QJsonObject{{QStringLiteral("system"), str(copy, "system")}, {QStringLiteral("id"), str(copy, "id")}};
                break;
            }
            }
        }
    }
    return out;
}

void RecoveryLogsDialog::updateButtons()
{
    const bool busy = m_reading > 0 || m_removing > 0;
    const Selection chosen = selection();
    m_refresh->setEnabled(!busy);
    m_delete->setEnabled(!m_removing && chosen.count());
    m_delete->setText(chosen.count() ? QStringLiteral("Удалить отмеченное (%1)…").arg(chosen.count())
                                     : QStringLiteral("Удалить отмеченное…"));
    m_list->setEnabled(!m_removing);
    QStringList lines = m_errors;
    if (m_removing)
        lines = QStringList{QStringLiteral("Удаление…")};
    else if (!m_cleanReason.isEmpty())
        lines << QStringLiteral("Удалить файлы на хосте сейчас нельзя: ") + m_cleanReason;
    if (!m_removing && chosen.size)
        lines << QStringLiteral("На хосте освободится: %1").arg(cloneSizeText(chosen.size));
    m_status->setText(lines.join(QLatin1Char('\n')));
    m_status->setVisible(!lines.isEmpty());
}

QString RecoveryLogsDialog::question(const QString &host, const Selection &selection)
{
    QStringList lines{QStringLiteral("Удалить журналы и копии DNO Recovery хоста «%1»?").arg(host), QString()};
    if (!selection.jobs.isEmpty())
        lines << QStringLiteral("Журналы заданий на сервере: %1").arg(selection.jobs.size());
    if (!selection.logs.isEmpty())
        lines << QStringLiteral("Журналы сеансов на хосте: %1").arg(selection.logs.size());
    if (!selection.grub.isEmpty())
        lines << QStringLiteral("Копии настроек GRUB на хосте: %1").arg(selection.grub.size());
    if (!selection.previous.isEmpty())
        lines << QStringLiteral("Предыдущая версия DNO Recovery на хосте");
    lines << QString() << QStringLiteral("Вернуть удалённое нельзя.");
    if (!selection.grub.isEmpty())
        lines << QStringLiteral("Восстановить настройки GRUB из удалённых копий не получится.");
    if (!selection.previous.isEmpty())
        lines << QStringLiteral("«Восстановить предыдущую версию…» станет недоступно до следующего обновления Recovery.");
    return lines.join(QLatin1Char('\n'));
}

void RecoveryLogsDialog::removeChecked()
{
    const Selection chosen = selection();
    if (!chosen.count() || m_removing)
        return;
    if (QMessageBox::question(this, windowTitle(), question(m_name, chosen), QMessageBox::Yes | QMessageBox::No,
                              QMessageBox::No) != QMessageBox::Yes)
        return;
    m_errors.clear();
    m_removing = (chosen.jobs.isEmpty() ? 0 : 1) + (chosen.onHost() ? 1 : 0);
    updateButtons();
    if (!chosen.jobs.isEmpty()) {
        const QJsonObject body{{QStringLiteral("iid"), m_iid}, {QStringLiteral("ids"), QJsonArray::fromStringList(chosen.jobs)},
                               {QStringLiteral("confirm"), true}};
        m_connection->request("POST", QStringLiteral("/partitions/jobs/clean"), body, {}, this, [this](const ApiResult &result) {
            const qsizetype kept = result.object().value(QStringLiteral("kept")).toArray().size();
            finished(!result.ok ? QStringLiteral("Журналы заданий: ") + result.message
                     : kept     ? QStringLiteral("Заданий не удалено: %1 (ещё выполняются или показаны в сеансе Recovery)").arg(kept)
                                : QString());
        });
    }
    if (chosen.onHost()) {
        const QJsonObject body{{QStringLiteral("logs"), QJsonArray::fromStringList(chosen.logs)},
                               {QStringLiteral("previous"), chosen.previous}, {QStringLiteral("grub"), chosen.grub},
                               {QStringLiteral("confirm"), true}};
        m_connection->request("POST", QStringLiteral("/partitions/recovery-storage/%1").arg(m_iid), body, {}, this,
                              [this](const ApiResult &result) {
                                  QStringList errors;
                                  for (const QJsonValue &value : result.object().value(QStringLiteral("errors")).toArray())
                                      errors << value.toString();
                                  finished(!result.ok ? QStringLiteral("Файлы на хосте: ") + result.message
                                                      : errors.join(QLatin1Char('\n')));
                              }, HostCleanMs);
    }
}

void RecoveryLogsDialog::finished(const QString &error)
{
    if (!error.isEmpty())
        m_errors << QStringLiteral("Удалено не всё. ") + error;
    if (--m_removing == 0)
        reload();
    else
        updateButtons();
}

void RecoveryLogsDialog::showItem(QTreeWidgetItem *item)
{
    const int shown = ++m_shown;
    m_text->clear();
    const int kind = item ? item->data(0, KindRole).toInt() : None;
    if (kind == None)
        return;
    const QVariant data = item->data(0, DataRole);
    if (kind == Previous) {
        m_text->setPlainText(QStringLiteral(
            "Образ и настройки DNO Recovery, которые стояли на хосте до последнего обновления.\n\n"
            "Вернуть их: меню «DNO Recovery», «Восстановить предыдущую версию…»."));
        return;
    }
    if (kind == Grub) {
        const QJsonObject copy = data.toJsonObject();
        QStringList lines{QStringLiteral("Настройки GRUB до изменения «%1»").arg(str(copy, "title")),
                          QStringLiteral("Создана: %1").arg(copyTime(str(copy, "time")))};
        if (!str(copy, "name").isEmpty())
            lines << QStringLiteral("Система: %1").arg(str(copy, "name"));
        lines << QString() << QStringLiteral("Вернуть их: консоль DNO Recovery на хосте, «Загрузка UEFI», "
                                             "«Меню GRUB установленной системы».");
        m_text->setPlainText(lines.join(QLatin1Char('\n')));
        return;
    }
    m_text->setPlainText(QStringLiteral("Чтение…"));
    if (kind == Job) {
        const QJsonObject record = data.toJsonObject();
        m_connection->request("GET", QStringLiteral("/partitions/jobs/%1/log").arg(str(record, "id")), QJsonValue(), {}, this,
                              [this, record, shown](const ApiResult &result) {
                                  if (shown != m_shown)
                                      return;
                                  const QJsonArray lines = result.object().value(QStringLiteral("lines")).toArray();
                                  m_text->setPlainText(result.ok ? recoverystate::jobLogText(record, lines) : result.message);
                              });
        return;
    }
    m_connection->request("GET", QStringLiteral("/partitions/recovery-logs/%1").arg(m_iid), QJsonValue(),
                          {{QStringLiteral("name"), data.toString()}}, this, [this, shown](const ApiResult &result) {
                              if (shown == m_shown)
                                  m_text->setPlainText(result.ok ? str(result.object(), "text") : result.message);
                          }, HostReadMs);
}

QString RecoveryLogsDialog::logTitle(const QString &name)
{
    static const QRegularExpression pattern(QStringLiteral("^(\\d{8}-\\d{4})\\d\\d-(\\w+)\\.log$"));
    const QRegularExpressionMatch match = pattern.match(name);
    const QDateTime when = QDateTime::fromString(match.captured(1), QStringLiteral("yyyyMMdd-HHmm"));
    const QString boot = recoverystate::bootText(match.captured(2));
    if (!when.isValid() || boot.isEmpty())
        return name;
    return QStringLiteral("%1, %2").arg(when.toString(QStringLiteral("dd.MM.yyyy HH:mm")), boot);
}

} // namespace dno
