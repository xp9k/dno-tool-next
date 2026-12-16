#include "ui/settings/agenttasks.h"
#include "core/coreconnection.h"
#include "ui/commands/paramsdialog.h"
#include "ui/common/hintlabel.h"
#include "ui/common/icons.h"
#include "ui/settings/agentsdialog.h"

#include <QAction>
#include <QApplication>
#include <algorithm>
#include <functional>
#include <QBrush>
#include <QCheckBox>
#include <QClipboard>
#include <QColor>
#include <QDateTime>
#include <QDialogButtonBox>
#include <QSet>
#include <QFileDialog>
#include <QFontDatabase>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QTreeWidgetItemIterator>
#include <QKeySequence>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSaveFile>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QSplitter>
#include <QStyle>
#include <QTableWidget>
#include <QTreeWidget>
#include <QVBoxLayout>

namespace dno {

namespace agenttasks {

QJsonArray eligibleAgents(const QJsonArray &items)
{
    QJsonArray result;
    for (const QJsonValue &value : items) {
        const QJsonObject item = value.toObject();
        if (item.value(QStringLiteral("state")).toString() == QLatin1String("approved")
            && !item.value(QStringLiteral("host_iid")).toString().isEmpty()
            && item.value(QStringLiteral("allow_jobs")).toBool())
            result.append(item);
    }
    return result;
}

QString runStateText(const QString &state)
{
    if (state == QLatin1String("queued"))
        return QStringLiteral("В очереди");
    if (state == QLatin1String("running"))
        return QStringLiteral("Выполняется");
    if (state == QLatin1String("failed"))
        return QStringLiteral("Есть ошибки");
    if (state == QLatin1String("cancelled"))
        return QStringLiteral("Отменён");
    return QStringLiteral("Готово");
}

QString jobStateText(const QJsonObject &job)
{
    const QString status = job.value(QStringLiteral("status")).toString();
    if (status == QLatin1String("queued"))
        return QStringLiteral("В очереди");
    if (status == QLatin1String("sent"))
        return QStringLiteral("Передано агенту");
    if (status == QLatin1String("running"))
        return QStringLiteral("Выполняется");
    if (status == QLatin1String("failed"))
        return QStringLiteral("Ошибка");
    if (status == QLatin1String("error"))
        return QStringLiteral("Сбой агента");
    if (status == QLatin1String("cancelled"))
        return QStringLiteral("Отменено");
    if (status == QLatin1String("expired"))
        return QStringLiteral("Не взято агентом");
    return QStringLiteral("Готово");
}

QString durationText(double seconds)
{
    if (seconds < 0)
        return QString();
    const int total = int(seconds + 0.5);
    if (total < 60)
        return QStringLiteral("%1 с").arg(total);
    return QStringLiteral("%1 мин %2 с").arg(total / 60).arg(total % 60, 2, 10, QLatin1Char('0'));
}

} // namespace agenttasks

namespace {

QColor stateColor(const QString &state)
{
    if (state == QLatin1String("done"))
        return QColor(0x2e, 0x9d, 0x4f);
    if (state == QLatin1String("failed") || state == QLatin1String("error") || state == QLatin1String("expired"))
        return QColor(0xd0, 0x47, 0x3a);
    if (state == QLatin1String("running") || state == QLatin1String("sent"))
        return QColor(0x2f, 0x7f, 0xd1);
    if (state == QLatin1String("cancelled"))
        return QColor(0xb0, 0x7d, 0x1a);
    return QColor();
}

QString stateGlyph(const QString &state)
{
    if (state == QLatin1String("done"))
        return QStringLiteral("✔ ");
    if (state == QLatin1String("failed") || state == QLatin1String("error") || state == QLatin1String("expired"))
        return QStringLiteral("✖ ");
    if (state == QLatin1String("running") || state == QLatin1String("sent"))
        return QStringLiteral("● ");
    if (state == QLatin1String("cancelled"))
        return QStringLiteral("⊘ ");
    return QStringLiteral("○ ");
}

QString formatTime(double seconds)
{
    if (seconds <= 0)
        return QString();
    return QDateTime::fromMSecsSinceEpoch(qint64(seconds * 1000)).toString(QStringLiteral("dd.MM HH:mm:ss"));
}

QTableWidgetItem *stateItem(const QString &text, const QString &state)
{
    auto *item = new QTableWidgetItem(stateGlyph(state) + text);
    const QColor color = stateColor(state);
    if (color.isValid())
        item->setForeground(QBrush(color));
    return item;
}

void setupTable(QTableWidget *table)
{
    table->verticalHeader()->setVisible(false);
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setSelectionMode(QAbstractItemView::SingleSelection);
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->horizontalHeader()->setStretchLastSection(true);
}

constexpr int IidRole = Qt::UserRole;
constexpr int ParamsRole = Qt::UserRole + 1;
// Адрес хоста и признак «агент на связи» для отбора.
constexpr int AddressRole = Qt::UserRole + 2;
constexpr int OnlineRole = Qt::UserRole + 3;

} // namespace

AgentRunDialog::AgentRunDialog(CoreConnection *connection, const QJsonArray &agents, QWidget *parent)
    : QDialog(parent)
{
    setWindowTitle(QStringLiteral("Выполнить задачу на агентах"));
    resize(760, 520);
    for (const QJsonValue &value : agents) {
        const QJsonObject agent = value.toObject();
        const QString host = agent.value(QStringLiteral("host_iid")).toString();
        if (!host.isEmpty() && agent.value(QStringLiteral("state")).toString() == QLatin1String("approved"))
            m_agents.insert(host, agent);
    }
    auto *layout = new QVBoxLayout(this);
    auto *split = new QSplitter(Qt::Horizontal);
    auto *left = new QWidget;
    auto *leftLayout = new QVBoxLayout(left);
    leftLayout->setContentsMargins(0, 0, 0, 0);
    leftLayout->addWidget(new QLabel(QStringLiteral("Хосты")));
    m_hostSearch = new QLineEdit;
    m_hostSearch->setPlaceholderText(QStringLiteral("Поиск хоста: имя или адрес"));
    m_hostSearch->setClearButtonEnabled(true);
    leftLayout->addWidget(m_hostSearch);
    m_hosts = new QTreeWidget;
    m_hosts->setHeaderHidden(true);
    leftLayout->addWidget(m_hosts, 1);
    m_onlyAvailable = new QCheckBox(QStringLiteral("Только хосты, которым можно дать задачу"));
    m_onlyAvailable->setChecked(true);
    m_onlyAvailable->setToolTip(QStringLiteral("Скрыть хосты без агента или без разрешения «Агент выполняет задачи»"));
    leftLayout->addWidget(m_onlyAvailable);
    m_onlyOnline = new QCheckBox(QStringLiteral("Только агенты на связи"));
    m_onlyOnline->setToolTip(QStringLiteral("Скрыть хосты, агент которых сейчас не на связи"));
    leftLayout->addWidget(m_onlyOnline);
    split->addWidget(left);
    auto *right = new QWidget;
    m_taskPane = right;
    auto *rightLayout = new QVBoxLayout(right);
    rightLayout->setContentsMargins(0, 0, 0, 0);
    rightLayout->addWidget(new QLabel(QStringLiteral("Задача")));
    m_taskSearch = new QLineEdit;
    m_taskSearch->setPlaceholderText(QStringLiteral("Поиск задачи"));
    m_taskSearch->setClearButtonEnabled(true);
    rightLayout->addWidget(m_taskSearch);
    m_tasks = new QTreeWidget;
    m_tasks->setHeaderHidden(true);
    rightLayout->addWidget(m_tasks, 1);
    m_taskNote = new HintLabel(QString());
    rightLayout->addWidget(m_taskNote);
    split->addWidget(right);
    split->setStretchFactor(0, 1);
    split->setStretchFactor(1, 1);
    layout->addWidget(split, 1);
    m_summary = new QLabel;
    layout->addWidget(m_summary);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    m_ok = buttons->button(QDialogButtonBox::Ok);
    m_ok->setText(QStringLiteral("Выполнить"));
    buttons->button(QDialogButtonBox::Cancel)->setText(QStringLiteral("Отмена"));
    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    layout->addWidget(buttons);

    connect(m_hosts, &QTreeWidget::itemChanged, this, &AgentRunDialog::hostChecked);
    connect(m_tasks, &QTreeWidget::itemSelectionChanged, this, &AgentRunDialog::update);
    connect(m_tasks, &QTreeWidget::itemDoubleClicked, this, [this](QTreeWidgetItem *item) {
        if (item && !item->data(0, IidRole).toString().isEmpty() && m_ok->isEnabled())
            accept();
    });
    connect(m_onlyAvailable, &QCheckBox::toggled, this, &AgentRunDialog::applyFilter);
    connect(m_onlyOnline, &QCheckBox::toggled, this, &AgentRunDialog::applyFilter);
    connect(m_hostSearch, &QLineEdit::textChanged, this, &AgentRunDialog::applyFilter);
    connect(m_taskSearch, &QLineEdit::textChanged, this, &AgentRunDialog::applyTaskFilter);

    if (connection) {
        connection->get(QStringLiteral("/hosts"), this, [this, connection](const ApiResult &hosts) {
            const QJsonArray tree = hosts.ok ? hosts.object().value(QStringLiteral("tree")).toArray() : QJsonArray();
            connection->get(QStringLiteral("/commands"), this, [this, tree](const ApiResult &tasks) {
                populate(tree, tasks.ok ? tasks.object().value(QStringLiteral("tasks")).toArray() : QJsonArray());
            });
        });
    }
    update();
}

void AgentRunDialog::populate(const QJsonArray &hostTree, const QJsonArray &taskTree)
{
    {
        const QSignalBlocker blocker(m_hosts);
        m_hosts->clear();
        fillHosts(hostTree, nullptr);
    }
    m_tasks->clear();
    fillTasks(taskTree, nullptr);
    applyPreset();
    applyFilter();
    applyTaskFilter();
    update();
}

void AgentRunDialog::setFixedTask(const QString &taskName)
{
    m_fixedTask = taskName;
    setWindowTitle(QStringLiteral("Хосты запуска «%1»").arg(taskName));
    m_taskPane->hide();
    m_ok->setText(QStringLiteral("Сохранить"));
    resize(420, height());
    update();
}

void AgentRunDialog::setPreset(const QStringList &agentIds)
{
    m_preset = agentIds;
    applyPreset();
    update();
}

void AgentRunDialog::applyPreset()
{
    if (m_preset.isEmpty() || m_hosts->topLevelItemCount() == 0)
        return;
    const QSet<QString> wanted(m_preset.cbegin(), m_preset.cend());
    QTreeWidgetItem *any = nullptr;
    {
        const QSignalBlocker blocker(m_hosts);
        for (QTreeWidgetItemIterator it(m_hosts); *it; ++it) {
            if ((*it)->childCount() == 0 && ((*it)->flags() & Qt::ItemIsUserCheckable)
                && wanted.contains((*it)->data(0, IidRole).toString())) {
                (*it)->setCheckState(0, Qt::Checked);
                any = *it;
            }
        }
    }
    // Состояния папок пересчитывает обработчик отметки.
    if (any)
        hostChecked(any, 0);
}

QSet<QString> AgentRunDialog::availableAgents() const
{
    QSet<QString> ids;
    for (QTreeWidgetItemIterator it(m_hosts); *it; ++it)
        if ((*it)->childCount() == 0 && ((*it)->flags() & Qt::ItemIsUserCheckable))
            ids.insert((*it)->data(0, IidRole).toString());
    return ids;
}

void AgentRunDialog::fillHosts(const QJsonArray &tree, QTreeWidgetItem *parent)
{
    for (const QJsonValue &value : tree) {
        const QJsonObject node = value.toObject();
        if (node.value(QStringLiteral("kind")).toString() == QLatin1String("folder")) {
            auto *folder = parent ? new QTreeWidgetItem(parent) : new QTreeWidgetItem(m_hosts);
            folder->setText(0, node.value(QStringLiteral("name")).toString());
            folder->setIcon(0, icons::icon(QStringLiteral("folder")));
            folder->setFlags(folder->flags() | Qt::ItemIsUserCheckable);
            folder->setCheckState(0, Qt::Unchecked);
            fillHosts(node.value(QStringLiteral("children")).toArray(), folder);
            continue;
        }
        const QJsonObject object = node.value(QStringLiteral("host")).toObject();
        auto *item = parent ? new QTreeWidgetItem(parent) : new QTreeWidgetItem(m_hosts);
        const QString iid = object.value(QStringLiteral("iid")).toString();
        item->setText(0, object.value(QStringLiteral("name")).toString());
        item->setData(0, AddressRole, object.value(QStringLiteral("host")).toString());
        const QJsonObject agent = m_agents.value(iid);
        QString reason;
        if (agent.isEmpty())
            reason = QStringLiteral("У хоста нет привязанного агента");
        else if (!agent.value(QStringLiteral("allow_jobs")).toBool())
            reason = QStringLiteral("У агента не включено «Агент выполняет задачи» (вкладка «Агент» свойств хоста)");
        if (reason.isEmpty()) {
            const bool online = agent.value(QStringLiteral("online")).toBool();
            item->setData(0, OnlineRole, online);
            item->setIcon(0, icons::icon(online ? QStringLiteral("online") : QStringLiteral("offline")));
            item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
            item->setCheckState(0, Qt::Unchecked);
            item->setData(0, IidRole, agent.value(QStringLiteral("agent_id")).toString());
            item->setToolTip(0, online ? QStringLiteral("Агент на связи")
                                       : QStringLiteral("Агент не на связи: задание подождёт его в очереди 15 минут"));
        } else {
            item->setIcon(0, icons::icon(QStringLiteral("default")));
            item->setFlags(item->flags() & ~(Qt::ItemIsEnabled | Qt::ItemIsUserCheckable));
            item->setData(0, ParamsRole, true);  // отметка недоступного хоста
            item->setToolTip(0, reason);
        }
    }
}

void AgentRunDialog::fillTasks(const QJsonArray &tree, QTreeWidgetItem *parent)
{
    for (const QJsonValue &value : tree) {
        const QJsonObject object = value.toObject();
        if (object.contains(QStringLiteral("commands"))) {
            auto *item = parent ? new QTreeWidgetItem(parent) : new QTreeWidgetItem(m_tasks);
            item->setText(0, object.value(QStringLiteral("name")).toString());
            item->setIcon(0, icons::icon(QStringLiteral("command")));
            item->setData(0, IidRole, object.value(QStringLiteral("iid")).toString());
            item->setData(0, ParamsRole, object.value(QStringLiteral("params")).toArray().toVariantList());
            const QString description = object.value(QStringLiteral("description")).toString();
            if (!description.isEmpty())
                item->setToolTip(0, description);
            continue;
        }
        for (auto it = object.constBegin(); it != object.constEnd(); ++it) {
            if (!it.value().isArray())
                continue;
            auto *folder = parent ? new QTreeWidgetItem(parent) : new QTreeWidgetItem(m_tasks);
            folder->setText(0, it.key());
            folder->setIcon(0, icons::icon(QStringLiteral("folder")));
            fillTasks(it.value().toArray(), folder);
        }
    }
}

namespace {

bool isHost(const QTreeWidgetItem *item)
{
    return item->childCount() == 0 && (item->flags() & Qt::ItemIsUserCheckable) && !item->data(0, IidRole).toString().isEmpty();
}

// Отмечаемые хосты под элементом (сам элемент, если он хост).
void collectHosts(QTreeWidgetItem *item, QList<QTreeWidgetItem *> &out)
{
    if (isHost(item)) {
        out.append(item);
        return;
    }
    for (int i = 0; i < item->childCount(); ++i)
        collectHosts(item->child(i), out);
}

// Условия отбора хостов окна.
struct HostFilter {
    QString needle;
    bool onlyAvailable = false;
    bool onlyOnline = false;
};

// Папка скрыта, если в ней нечего показать; хост - если не проходит отбор. Папка, имя которой
// совпало с поиском, показывает все свои хосты (остальные условия действуют).
bool hideBranch(QTreeWidgetItem *item, const HostFilter &filter, bool folderMatched = false)
{
    if (item->childCount() == 0 && (isHost(item) || item->data(0, ParamsRole).toBool())) {
        const bool available = isHost(item);
        const bool matched = folderMatched || filter.needle.isEmpty()
                             || item->text(0).toLower().contains(filter.needle)
                             || item->data(0, AddressRole).toString().toLower().contains(filter.needle);
        const bool hide = !matched || (filter.onlyAvailable && !available)
                          || (filter.onlyOnline && !(available && item->data(0, OnlineRole).toBool()));
        item->setHidden(hide);
        return hide;
    }
    const bool matched = folderMatched || (!filter.needle.isEmpty() && item->text(0).toLower().contains(filter.needle));
    bool allHidden = true;
    for (int i = 0; i < item->childCount(); ++i)
        if (!hideBranch(item->child(i), filter, matched))
            allHidden = false;
    const bool filtering = filter.onlyAvailable || filter.onlyOnline || !filter.needle.isEmpty();
    const bool hide = filtering && allHidden;
    item->setHidden(hide);
    if (!hide && !filter.needle.isEmpty())
        item->setExpanded(true);
    return hide;
}

// Задачи по имени и описанию; папка с совпавшим именем показывает все свои задачи.
bool hideTask(QTreeWidgetItem *item, const QString &needle, bool folderMatched = false)
{
    if (!item->data(0, IidRole).toString().isEmpty()) {
        const bool hide = !folderMatched && !needle.isEmpty() && !item->text(0).toLower().contains(needle)
                          && !item->toolTip(0).toLower().contains(needle);
        item->setHidden(hide);
        return hide;
    }
    const bool matched = folderMatched || (!needle.isEmpty() && item->text(0).toLower().contains(needle));
    bool allHidden = true;
    for (int i = 0; i < item->childCount(); ++i)
        if (!hideTask(item->child(i), needle, matched))
            allHidden = false;
    const bool hide = !needle.isEmpty() && allHidden;
    item->setHidden(hide);
    if (!hide && !needle.isEmpty())
        item->setExpanded(true);
    return hide;
}

} // namespace

void AgentRunDialog::applyFilter()
{
    const HostFilter filter{m_hostSearch->text().trimmed().toLower(), m_onlyAvailable->isChecked(), m_onlyOnline->isChecked()};
    for (int i = 0; i < m_hosts->topLevelItemCount(); ++i)
        hideBranch(m_hosts->topLevelItem(i), filter);
}

void AgentRunDialog::applyTaskFilter()
{
    const QString needle = m_taskSearch->text().trimmed().toLower();
    for (int i = 0; i < m_tasks->topLevelItemCount(); ++i)
        hideTask(m_tasks->topLevelItem(i), needle);
}

void AgentRunDialog::hostChecked(QTreeWidgetItem *item, int column)
{
    if (column != 0 || !(item->flags() & Qt::ItemIsUserCheckable))
        return;
    const QSignalBlocker blocker(m_hosts);
    if (!isHost(item)) {
        // Папка: состояние переходит на все её доступные хосты.
        QList<QTreeWidgetItem *> hosts;
        collectHosts(item, hosts);
        // Отбор окна: папка отмечает только видимые хосты.
        hosts.erase(std::remove_if(hosts.begin(), hosts.end(), [](QTreeWidgetItem *host) { return host->isHidden(); }),
                    hosts.end());
        const Qt::CheckState state = item->checkState(0) == Qt::Unchecked ? Qt::Unchecked : Qt::Checked;
        for (QTreeWidgetItem *host : hosts)
            host->setCheckState(0, state);
        item->setCheckState(0, hosts.isEmpty() ? Qt::Unchecked : state);
    }
    // Состояние папок выше и ниже по хостам внутри.
    std::function<void(QTreeWidgetItem *)> refresh = [&](QTreeWidgetItem *node) {
        if (isHost(node))
            return;
        QList<QTreeWidgetItem *> hosts;
        collectHosts(node, hosts);
        int on = 0;
        for (QTreeWidgetItem *host : hosts)
            on += host->checkState(0) == Qt::Checked ? 1 : 0;
        if (node->flags() & Qt::ItemIsUserCheckable)
            node->setCheckState(0, hosts.isEmpty() || on == 0 ? Qt::Unchecked
                                                             : (on == hosts.size() ? Qt::Checked : Qt::PartiallyChecked));
        for (int i = 0; i < node->childCount(); ++i)
            refresh(node->child(i));
    };
    for (int i = 0; i < m_hosts->topLevelItemCount(); ++i)
        refresh(m_hosts->topLevelItem(i));
    update();
}

QStringList AgentRunDialog::selectedAgents() const
{
    QStringList ids;
    for (QTreeWidgetItemIterator it(m_hosts); *it; ++it)
        if (isHost(*it) && (*it)->checkState(0) == Qt::Checked)
            ids << (*it)->data(0, IidRole).toString();
    return ids;
}

QString AgentRunDialog::taskIid() const
{
    QTreeWidgetItem *item = m_tasks->currentItem();
    return item ? item->data(0, IidRole).toString() : QString();
}

QString AgentRunDialog::taskName() const
{
    QTreeWidgetItem *item = m_tasks->currentItem();
    return item && !taskIid().isEmpty() ? item->text(0) : QString();
}

QStringList AgentRunDialog::taskParams() const
{
    QStringList parameters;
    QTreeWidgetItem *item = m_tasks->currentItem();
    if (item && !taskIid().isEmpty())
        for (const QVariant &value : item->data(0, ParamsRole).toList())
            parameters.append(value.toString());
    return parameters;
}

void AgentRunDialog::update()
{
    const int count = selectedAgents().size();
    const bool haveTask = !m_fixedTask.isEmpty() || !taskIid().isEmpty();
    const QStringList parameters = taskParams();
    m_taskNote->setText(!haveTask ? QStringLiteral("Выберите задачу из дерева.")
                                  : parameters.isEmpty()
                                        ? QStringLiteral("У задачи нет параметров.")
                                        : QStringLiteral("Значения параметров (%1) спросим после «Выполнить».")
                                              .arg(parameters.size()));
    m_summary->setText(QStringLiteral("Выбрано хостов: %1").arg(count));
    m_ok->setEnabled(count > 0 && haveTask);
}

AgentTasksWidget::AgentTasksWidget(CoreConnection *connection, QWidget *parent) : QWidget(parent), m_connection(connection)
{
    auto *layout = new QVBoxLayout(this);
    layout->addWidget(new HintLabel(QStringLiteral(
        "Задачи из редактора задач выполняют агенты хостов: ядро подписывает задание, агент проверяет подпись и "
        "запускает шаги SSH от root. Выполнять задачи могут только агенты с отметкой «Агент выполняет задачи» "
        "(вкладка «Агент» свойств хоста). Файловые и локальные шаги агентам не подходят.")));
    m_add = new QPushButton(QStringLiteral("Добавить…"));
    m_add->setToolTip(QStringLiteral("Выбрать хосты и задачу, ввести значения параметров и запустить"));
    connect(m_add, &QPushButton::clicked, this, &AgentTasksWidget::addRun);
    // Как в главном окне: слева хосты (хосты выбранного запуска деревом), справа запуски и результат.
    auto *split = new QSplitter(Qt::Horizontal);
    m_split = split;
    auto *right = new QSplitter(Qt::Vertical);
    auto *runsBox = new QWidget;
    auto *runsLayout = new QVBoxLayout(runsBox);
    runsLayout->setContentsMargins(0, 0, 0, 0);
    runsLayout->addWidget(new QLabel(QStringLiteral("Запуски")));
    m_runs = new QTableWidget(0, 4);
    m_runs->setHorizontalHeaderLabels({QStringLiteral("Время"), QStringLiteral("Задача"), QStringLiteral("Хосты"),
                                       QStringLiteral("Состояние")});
    setupTable(m_runs);
    m_runs->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
    m_runs->horizontalHeader()->setStretchLastSection(false);
    runsLayout->addWidget(m_runs, 1);
    auto *runButtons = new QHBoxLayout;
    m_cancel = new QPushButton(QStringLiteral("Отменить"));
    m_cancel->setToolTip(QStringLiteral("Остановить запуск: невзятые задания снимаются, выполняемые прерываются"));
    m_retry = new QPushButton(QStringLiteral("Повторить на ошибках"));
    m_retry->setToolTip(QStringLiteral("Новый запуск тех же команд на агентах, где была ошибка или отмена"));
    m_delete = new QPushButton(QStringLiteral("Удалить запуск"));
    connect(m_cancel, &QPushButton::clicked, this, &AgentTasksWidget::cancelRun);
    connect(m_retry, &QPushButton::clicked, this, &AgentTasksWidget::retryRun);
    connect(m_delete, &QPushButton::clicked, this, &AgentTasksWidget::deleteRun);
    runButtons->addWidget(m_add);
    runButtons->addWidget(m_cancel);
    runButtons->addWidget(m_retry);
    runButtons->addWidget(m_delete);
    runButtons->addStretch(1);
    runsLayout->addLayout(runButtons);
    right->addWidget(runsBox);

    auto *jobsBox = new QWidget;
    auto *jobsLayout = new QVBoxLayout(jobsBox);
    jobsLayout->setContentsMargins(0, 0, 0, 0);
    jobsLayout->addWidget(new QLabel(QStringLiteral("Хосты")));
    m_jobs = new QTreeWidget;
    m_jobs->setColumnCount(3);
    m_jobs->setHeaderLabels({QStringLiteral("Хост"), QStringLiteral("Состояние"), QStringLiteral("Время")});
    m_jobs->setSelectionMode(QAbstractItemView::SingleSelection);
    m_jobs->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_jobs->header()->setSectionResizeMode(0, QHeaderView::Stretch);
    m_jobs->header()->setStretchLastSection(false);
    m_jobs->setContextMenuPolicy(Qt::ActionsContextMenu);
    jobsLayout->addWidget(m_jobs, 1);
    auto *jobButtons = new QHBoxLayout;
    m_editHosts = new QPushButton(QStringLiteral("Изменить хосты…"));
    m_editHosts->setToolTip(QStringLiteral("Добавить хосты в запуск или убрать их: новые получают те же команды"));
    m_removeHost = new QPushButton(QStringLiteral("Убрать хост"));
    m_removeHost->setToolTip(QStringLiteral("Убрать выбранный хост из запуска (Delete); выполняющееся задание прерывается"));
    connect(m_editHosts, &QPushButton::clicked, this, &AgentTasksWidget::editHosts);
    connect(m_removeHost, &QPushButton::clicked, this, &AgentTasksWidget::removeSelectedHost);
    jobButtons->addWidget(m_editHosts);
    jobButtons->addWidget(m_removeHost);
    jobButtons->addStretch(1);
    jobsLayout->addLayout(jobButtons);
    auto *removeAction = new QAction(QStringLiteral("Убрать хост"), m_jobs);
    removeAction->setShortcut(QKeySequence::Delete);
    removeAction->setShortcutContext(Qt::WidgetShortcut);
    connect(removeAction, &QAction::triggered, this, &AgentTasksWidget::removeSelectedHost);
    auto *editAction = new QAction(QStringLiteral("Изменить хосты…"), m_jobs);
    connect(editAction, &QAction::triggered, this, &AgentTasksWidget::editHosts);
    m_jobs->addActions({editAction, removeAction});
    split->addWidget(jobsBox);
    auto *outBox = new QWidget;
    auto *outLayout = new QVBoxLayout(outBox);
    outLayout->setContentsMargins(0, 0, 0, 0);
    outLayout->addWidget(new QLabel(QStringLiteral("Результат")));
    m_output = new QPlainTextEdit;
    m_output->setReadOnly(true);
    m_output->setLineWrapMode(QPlainTextEdit::NoWrap);
    m_output->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    m_output->setPlaceholderText(QStringLiteral("Выберите хост запуска, чтобы увидеть вывод"));
    outLayout->addWidget(m_output, 1);
    m_outputNote = new QLabel;
    m_outputNote->setWordWrap(true);
    m_outputNote->hide();
    outLayout->addWidget(m_outputNote);
    auto *outButtons = new QHBoxLayout;
    m_wrap = new QCheckBox(QStringLiteral("Перенос строк"));
    m_wrap->setToolTip(QStringLiteral("Переносить длинные строки вывода по ширине окна"));
    connect(m_wrap, &QCheckBox::toggled, this, [this](bool on) {
        m_output->setLineWrapMode(on ? QPlainTextEdit::WidgetWidth : QPlainTextEdit::NoWrap);
    });
    outButtons->addWidget(m_wrap);
    m_copy = new QPushButton(QStringLiteral("Копировать"));
    m_save = new QPushButton(QStringLiteral("Сохранить…"));
    connect(m_copy, &QPushButton::clicked, this, [this] { QApplication::clipboard()->setText(m_output->toPlainText()); });
    connect(m_save, &QPushButton::clicked, this, [this] {
        const QString path = QFileDialog::getSaveFileName(this, QStringLiteral("Сохранить вывод"),
                                                          QStringLiteral("output.txt"));
        if (path.isEmpty())
            return;
        QSaveFile file(path);
        if (file.open(QIODevice::WriteOnly)) {
            file.write(m_output->toPlainText().toUtf8());
            file.commit();
        }
    });
    outButtons->addWidget(m_copy);
    outButtons->addWidget(m_save);
    outButtons->addStretch(1);
    outLayout->addLayout(outButtons);
    right->addWidget(outBox);
    right->setStretchFactor(0, 2);
    right->setStretchFactor(1, 3);
    split->addWidget(right);
    split->setStretchFactor(0, 2);
    split->setStretchFactor(1, 3);
    split->setSizes({360, 540});
    split->setChildrenCollapsible(false);
    layout->addWidget(split, 1);
    // Раскрытая папка может не помещаться в прежнюю ширину дерева.
    connect(m_jobs, &QTreeWidget::itemExpanded, this, &AgentTasksWidget::fitJobsWidth);

    m_status = new QLabel;
    m_status->setWordWrap(true);
    layout->addWidget(m_status);

    connect(m_runs, &QTableWidget::itemSelectionChanged, this, [this] {
        const auto rows = m_runs->selectionModel()->selectedRows();
        if (rows.isEmpty())
            return;
        const QString id = m_runs->item(rows.first().row(), 0)->data(IidRole).toString();
        if (id != m_runId)
            loadRun(id);
        else
            updateButtons();
    });
    connect(m_jobs, &QTreeWidget::itemSelectionChanged, this, [this] {
        const QString id = selectedJobId();
        if (id != m_jobId) {
            m_jobId = id;
            loadOutput(true);
        }
        updateButtons();
    });
    updateButtons();
}

void AgentTasksWidget::reload()
{
    loadHosts();
    loadRuns();
}

void AgentTasksWidget::loadHosts()
{
    m_connection->get(QStringLiteral("/hosts"), this, [this](const ApiResult &result) {
        if (!result.ok)
            return;
        m_hostFolders.clear();
        for (const agents::HostChoice &host : agents::flattenHosts(result.object().value(QStringLiteral("tree")).toArray()))
            m_hostFolders.insert(host.iid, host.folder);
        if (!m_runObject.isEmpty())
            fillJobs(m_runObject);
    });
}

void AgentTasksWidget::setAgents(const QJsonArray &items)
{
    m_agents = items;
    updateButtons();
}

void AgentTasksWidget::setManageEnabled(bool enabled)
{
    m_manage = enabled;
    updateButtons();
}

void AgentTasksWidget::handleEvent(const QString &type, const QJsonObject &data)
{
    if (type == QLatin1String("hosts.changed")) {
        loadHosts();
        return;
    }
    if (type != QLatin1String("agents.jobs"))
        return;
    loadRuns();
    if (!m_runId.isEmpty() && data.value(QStringLiteral("run_ids")).toArray().contains(m_runId))
        loadRun(m_runId);
}

void AgentTasksWidget::loadRuns()
{
    m_connection->get(QStringLiteral("/agents/runs"), this, [this](const ApiResult &result) {
        if (result.ok)
            fillRuns(result.object().value(QStringLiteral("items")).toArray());
    });
}

void AgentTasksWidget::fillRuns(const QJsonArray &items)
{
    const QSignalBlocker blocker(m_runs);
    m_runs->setRowCount(0);
    int selectRow = -1;
    for (const QJsonValue &value : items) {
        const QJsonObject run = value.toObject();
        const int row = m_runs->rowCount();
        m_runs->insertRow(row);
        const QString id = run.value(QStringLiteral("run_id")).toString();
        auto *time = new QTableWidgetItem(formatTime(run.value(QStringLiteral("created")).toDouble()));
        time->setData(IidRole, id);
        m_runs->setItem(row, 0, time);
        m_runs->setItem(row, 1, new QTableWidgetItem(run.value(QStringLiteral("task_name")).toString()));
        const QJsonObject counts = run.value(QStringLiteral("counts")).toObject();
        m_runs->setItem(row, 2, new QTableWidgetItem(QStringLiteral("%1 из %2")
                                                         .arg(counts.value(QStringLiteral("done")).toInt())
                                                         .arg(run.value(QStringLiteral("total")).toInt())));
        const QString state = run.value(QStringLiteral("state")).toString();
        m_runs->setItem(row, 3, stateItem(agenttasks::runStateText(state), state == QLatin1String("queued") ? QString() : state));
        if (id == m_runId || id == m_selectAfterLoad)
            selectRow = row;
    }
    m_runs->resizeColumnToContents(0);
    m_runs->resizeColumnToContents(2);
    m_runs->resizeColumnToContents(3);
    if (selectRow >= 0) {
        const QString id = m_runs->item(selectRow, 0)->data(IidRole).toString();
        const bool fresh = id != m_runId;
        m_runs->selectRow(selectRow);
        m_selectAfterLoad.clear();
        if (fresh)
            loadRun(id);
    } else if (!items.isEmpty() && m_runId.isEmpty()) {
        m_runs->selectRow(0);
        loadRun(m_runs->item(0, 0)->data(IidRole).toString());
    } else if (!m_runId.isEmpty()) {
        m_runId.clear();
        m_runObject = QJsonObject();
        m_jobs->clear();
        m_output->clear();
    }
    updateButtons();
}

void AgentTasksWidget::selectRun(const QString &runId)
{
    m_selectAfterLoad = runId;
    loadRuns();
}

void AgentTasksWidget::loadRun(const QString &runId)
{
    if (runId != m_runId) {
        m_jobId.clear();
        m_output->clear();
    }
    m_runId = runId;
    const int token = ++m_runToken;
    m_connection->get(QStringLiteral("/agents/runs/%1").arg(runId), this, [this, token, runId](const ApiResult &result) {
        if (token != m_runToken || !result.ok)
            return;
        m_runObject = result.object();
        fillJobs(m_runObject);
        emit runLoaded(runId);
    });
}

namespace {

// Худшее состояние группы заданий: оно задаёт цвет и значок папки.
QString worstState(const QStringList &states)
{
    for (const char *name : {"failed", "error", "expired", "running", "sent", "queued", "cancelled"})
        if (states.contains(QLatin1String(name)))
            return QString::fromLatin1(name);
    return QStringLiteral("done");
}

void setStateCell(QTreeWidgetItem *item, const QString &text, const QString &state)
{
    item->setText(1, stateGlyph(state) + text);
    const QColor color = stateColor(state);
    if (color.isValid())
        item->setForeground(1, QBrush(color));
}

QString treePath(const QTreeWidgetItem *item)
{
    QStringList parts;
    for (; item; item = item->parent())
        parts.prepend(item->text(0));
    return parts.join(QLatin1Char('/'));
}

} // namespace

QString AgentTasksWidget::selectedJobId() const
{
    QTreeWidgetItem *item = m_jobs->currentItem();
    return item && item->isSelected() ? item->data(0, IidRole).toString() : QString();
}

QStringList AgentTasksWidget::jobIds() const
{
    QStringList ids;
    for (QTreeWidgetItemIterator it(m_jobs); *it; ++it) {
        const QString id = (*it)->data(0, IidRole).toString();
        if (!id.isEmpty())
            ids << id;
    }
    return ids;
}

void AgentTasksWidget::fitJobsWidth()
{
    // Первый столбец растягивается и при узком дереве сжимается до обрезанных имён: дерево расширяется
    // под содержимое (не больше 60% окна), уже заданную человеком большую ширину не уменьшает.
    const QList<int> sizes = m_split->sizes();
    const int total = sizes.value(0) + sizes.value(1);
    if (total <= 0)
        return;
    const QAbstractItemView *view = m_jobs;
    const int needed = view->sizeHintForColumn(0) + m_jobs->columnWidth(1) + m_jobs->columnWidth(2)
                       + 2 * m_jobs->frameWidth() + m_jobs->style()->pixelMetric(QStyle::PM_ScrollBarExtent);
    const int width = std::min(needed, total * 3 / 5);
    if (width > sizes.value(0))
        m_split->setSizes({width, total - width});
}

void AgentTasksWidget::fillJobs(const QJsonObject &run)
{
    const QString keep = m_jobId;
    {
        const QSignalBlocker blocker(m_jobs);
        // Раскрытые человеком папки остаются раскрытыми; по умолчанию дерево свёрнуто.
        QSet<QString> expanded;
        for (QTreeWidgetItemIterator it(m_jobs); *it; ++it)
            if ((*it)->isExpanded())
                expanded.insert(treePath(*it));
        m_jobs->clear();
        QHash<QString, QTreeWidgetItem *> folders;
        QHash<QTreeWidgetItem *, QStringList> folderStates;
        QTreeWidgetItem *select = nullptr;
        QTreeWidgetItem *firstTop = nullptr;
        const double now = double(QDateTime::currentSecsSinceEpoch());
        for (const QJsonValue &value : run.value(QStringLiteral("jobs")).toArray()) {
            const QJsonObject job = value.toObject();
            const QStringList path = m_hostFolders.value(job.value(QStringLiteral("host_iid")).toString());
            QTreeWidgetItem *parent = nullptr;
            QStringList chain;
            for (const QString &name : path) {
                chain << name;
                const QString key = chain.join(QLatin1Char('/'));
                QTreeWidgetItem *folder = folders.value(key);
                if (!folder) {
                    folder = parent ? new QTreeWidgetItem(parent) : new QTreeWidgetItem(m_jobs);
                    folder->setText(0, name);
                    folder->setIcon(0, icons::icon(QStringLiteral("folder")));
                    folder->setFlags(folder->flags() & ~Qt::ItemIsSelectable);
                    folders.insert(key, folder);
                }
                parent = folder;
            }
            auto *host = parent ? new QTreeWidgetItem(parent) : new QTreeWidgetItem(m_jobs);
            const QString id = job.value(QStringLiteral("job_id")).toString();
            host->setText(0, job.value(QStringLiteral("host_name")).toString());
            host->setIcon(0, icons::icon(QStringLiteral("default")));
            host->setData(0, IidRole, id);
            const QString status = job.value(QStringLiteral("status")).toString();
            QString text = agenttasks::jobStateText(job);
            if (status == QLatin1String("failed") && !job.value(QStringLiteral("exit_code")).isNull())
                text += QStringLiteral(" (код %1)").arg(job.value(QStringLiteral("exit_code")).toInt());
            setStateCell(host, text, status == QLatin1String("queued") ? QString() : status);
            const QString error = job.value(QStringLiteral("error")).toString();
            if (!error.isEmpty())
                host->setToolTip(1, error);
            const double started = job.value(QStringLiteral("started")).toDouble();
            const double finished = job.value(QStringLiteral("finished")).toDouble();
            if (started > 0)
                host->setText(2, agenttasks::durationText((finished > 0 ? finished : now) - started));
            for (QTreeWidgetItem *folder = parent; folder; folder = folder->parent())
                folderStates[folder].append(status);
            if (id == keep)
                select = host;
            if (!parent && !firstTop)
                firstTop = host;
        }
        // Папка: сводка по её хостам цветом худшего состояния.
        for (auto it = folderStates.constBegin(); it != folderStates.constEnd(); ++it) {
            const int done = int(it.value().count(QStringLiteral("done")));
            const QString worst = worstState(it.value());
            setStateCell(it.key(), QStringLiteral("готово %1 из %2").arg(done).arg(it.value().size()),
                         worst == QLatin1String("queued") ? QString() : worst);
        }
        for (QTreeWidgetItemIterator it(m_jobs); *it; ++it)
            if (expanded.contains(treePath(*it)))
                (*it)->setExpanded(true);
        m_jobs->resizeColumnToContents(1);
        m_jobs->resizeColumnToContents(2);
        fitJobsWidth();
        // Выбор сохраняется; иначе первый хост вне папок (содержимое папок само не раскрывается).
        if (!select)
            select = firstTop;
        if (select) {
            m_jobs->setCurrentItem(select);
            select->setSelected(true);
        }
    }
    const QString now = selectedJobId();
    const bool changed = now != m_jobId;
    m_jobId = now;
    if (changed && now.isEmpty())
        m_output->clear();
    loadOutput(changed);
    updateButtons();
}

void AgentTasksWidget::loadOutput(bool reset)
{
    if (reset) {
        m_output->clear();
        m_outputSeq = 0;
        m_outputNote->hide();
    }
    if (m_jobId.isEmpty())
        return;
    const int token = ++m_outputToken;
    const QString job = m_jobId;
    m_connection->request("GET", QStringLiteral("/agents/jobs/%1/output").arg(job), QJsonValue(),
                          {{QStringLiteral("since"), QString::number(m_outputSeq)}}, this,
                          [this, token, job](const ApiResult &result) {
                              if (token != m_outputToken || job != m_jobId || !result.ok)
                                  return;
                              const QJsonObject data = result.object();
                              const QString text = data.value(QStringLiteral("text")).toString();
                              if (!text.isEmpty()) {
                                  QScrollBar *bar = m_output->verticalScrollBar();
                                  const bool atEnd = bar->value() >= bar->maximum() - 4;
                                  m_output->moveCursor(QTextCursor::End);
                                  m_output->insertPlainText(text);
                                  if (atEnd)
                                      bar->setValue(bar->maximum());
                              }
                              m_outputSeq = qint64(data.value(QStringLiteral("seq")).toDouble());
                              if (data.value(QStringLiteral("truncated")).toBool()) {
                                  m_outputNote->setText(QStringLiteral("Вывод обрезан: хранится первый мегабайт."));
                                  m_outputNote->show();
                              }
                              updateButtons();
                              emit outputLoaded(job);
                          });
}

void AgentTasksWidget::showStatus(const QString &text, bool error)
{
    m_status->setText(text);
    m_status->setStyleSheet(error ? QStringLiteral("color: #c0392b;") : QString());
}

void AgentTasksWidget::updateButtons()
{
    m_add->setEnabled(m_manage);
    const QJsonObject counts = m_runObject.value(QStringLiteral("counts")).toObject();
    const bool have = !m_runId.isEmpty();
    int active = 0;
    int bad = 0;
    for (const QString &name : {QStringLiteral("queued"), QStringLiteral("sent"), QStringLiteral("running")})
        active += counts.value(name).toInt();
    for (const QString &name : {QStringLiteral("failed"), QStringLiteral("error"), QStringLiteral("expired"),
                                QStringLiteral("cancelled")})
        bad += counts.value(name).toInt();
    m_cancel->setEnabled(m_manage && have && active > 0);
    m_retry->setEnabled(m_manage && have && active == 0 && bad > 0);
    m_delete->setEnabled(m_manage && have && active == 0);
    m_editHosts->setEnabled(m_manage && have);
    m_removeHost->setEnabled(m_manage && have && !m_jobId.isEmpty()
                             && m_runObject.value(QStringLiteral("jobs")).toArray().size() > 1);
    for (QAction *action : m_jobs->actions())
        action->setEnabled(action->text() == m_editHosts->text() ? m_editHosts->isEnabled() : m_removeHost->isEnabled());
    const bool output = !m_output->toPlainText().isEmpty();
    m_copy->setEnabled(output);
    m_save->setEnabled(output);
}

void AgentTasksWidget::addRun()
{
    AgentRunDialog dialog(m_connection, m_agents, this);
    if (dialog.exec() != QDialog::Accepted)
        return;
    QJsonObject params;
    const QStringList parameters = dialog.taskParams();
    if (!parameters.isEmpty()) {
        ParameterInputDialog input(parameters, this);
        if (input.exec() != QDialog::Accepted)
            return;
        params = input.data();
    }
    startTask(dialog.taskIid(), dialog.selectedAgents(), params);
}

void AgentTasksWidget::startTask(const QString &taskIid, const QStringList &agentIds, const QJsonObject &params)
{
    QJsonArray ids;
    for (const QString &id : agentIds)
        ids.append(id);
    QJsonObject body{{QStringLiteral("task_iid"), taskIid}, {QStringLiteral("agent_ids"), ids}};
    if (!params.isEmpty())
        body.insert(QStringLiteral("params"), params);
    m_add->setEnabled(false);
    m_connection->request("POST", QStringLiteral("/agents/runs"), body, {}, this, [this](const ApiResult &result) {
        updateButtons();
        if (!result.ok) {
            showStatus(result.message, true);
            emit started(false, result.message);
            return;
        }
        const QJsonObject data = result.object();
        QString text = QStringLiteral("Запущено на агентах: %1.").arg(data.value(QStringLiteral("started")).toInt());
        const QJsonArray skipped = data.value(QStringLiteral("skipped")).toArray();
        for (const QJsonValue &value : skipped)
            text += QStringLiteral(" %1: %2.").arg(value.toObject().value(QStringLiteral("host_name")).toString(),
                                                   value.toObject().value(QStringLiteral("reason")).toString());
        showStatus(text, false);
        emit started(true, text);
        selectRun(data.value(QStringLiteral("run_id")).toString());
    });
}

void AgentTasksWidget::cancelRun()
{
    if (m_runId.isEmpty())
        return;
    m_connection->request("POST", QStringLiteral("/agents/runs/%1/cancel").arg(m_runId), QJsonObject{}, {}, this,
                          [this](const ApiResult &result) {
                              showStatus(result.ok ? QStringLiteral("Запуск отменён") : result.message, !result.ok);
                          });
}

void AgentTasksWidget::retryRun()
{
    if (m_runId.isEmpty())
        return;
    m_connection->request("POST", QStringLiteral("/agents/runs/%1/retry").arg(m_runId), QJsonObject{}, {}, this,
                          [this](const ApiResult &result) {
                              if (!result.ok) {
                                  showStatus(result.message, true);
                                  return;
                              }
                              showStatus(QStringLiteral("Повторный запуск: агентов %1")
                                             .arg(result.object().value(QStringLiteral("started")).toInt()));
                              selectRun(result.object().value(QStringLiteral("run_id")).toString());
                          });
}

void AgentTasksWidget::deleteRun()
{
    if (m_runId.isEmpty())
        return;
    if (!m_quiet
        && QMessageBox::question(this, QStringLiteral("Удалить запуск"),
                                 QStringLiteral("Удалить запуск и вывод его заданий?")) != QMessageBox::Yes)
        return;
    m_connection->request("DELETE", QStringLiteral("/agents/runs/%1").arg(m_runId), QJsonValue(), {}, this,
                          [this](const ApiResult &result) {
                              if (!result.ok) {
                                  showStatus(result.message, true);
                                  return;
                              }
                              m_runId.clear();
                              m_runObject = QJsonObject();
                              m_jobs->clear();
                              m_output->clear();
                              loadRuns();
                          });
}

bool AgentTasksWidget::confirmRemoval(const QStringList &jobIds)
{
    QStringList busy;
    for (const QJsonValue &value : m_runObject.value(QStringLiteral("jobs")).toArray()) {
        const QJsonObject job = value.toObject();
        const QString status = job.value(QStringLiteral("status")).toString();
        if (jobIds.contains(job.value(QStringLiteral("job_id")).toString())
            && (status == QLatin1String("running") || status == QLatin1String("sent")))
            busy << job.value(QStringLiteral("host_name")).toString();
    }
    if (busy.isEmpty() || m_quiet)
        return true;
    return QMessageBox::question(this, QStringLiteral("Убрать хосты"),
                                 QStringLiteral("Задание уже выполняется на хостах: %1. Убрать их из запуска? "
                                                "Выполнение будет прервано.")
                                     .arg(busy.join(QStringLiteral(", "))))
           == QMessageBox::Yes;
}

void AgentTasksWidget::editHosts()
{
    if (m_runId.isEmpty())
        return;
    QStringList current;
    QHash<QString, QString> jobByAgent;
    for (const QJsonValue &value : m_runObject.value(QStringLiteral("jobs")).toArray()) {
        const QJsonObject job = value.toObject();
        const QString agent = job.value(QStringLiteral("agent_id")).toString();
        if (agent.isEmpty())
            continue;
        current << agent;
        jobByAgent.insert(agent, job.value(QStringLiteral("job_id")).toString());
    }
    AgentRunDialog dialog(m_connection, m_agents, this);
    dialog.setFixedTask(m_runObject.value(QStringLiteral("task_name")).toString());
    dialog.setPreset(current);
    if (dialog.exec() != QDialog::Accepted)
        return;
    const QStringList selected = dialog.selectedAgents();
    const QSet<QString> available = dialog.availableAgents();
    QStringList add;
    for (const QString &agent : selected)
        if (!current.contains(agent))
            add << agent;
    // Убираются только хосты, которые человек видел отмеченными и снял (недоступные в окне остаются).
    QStringList remove;
    for (const QString &agent : current)
        if (available.contains(agent) && !selected.contains(agent))
            remove << jobByAgent.value(agent);
    if (add.isEmpty() && remove.isEmpty())
        return;
    if (!confirmRemoval(remove))
        return;
    changeHosts(add, remove);
}

void AgentTasksWidget::removeSelectedHost()
{
    const QString job = selectedJobId();
    if (m_runId.isEmpty() || job.isEmpty() || !m_removeHost->isEnabled())
        return;
    if (!confirmRemoval({job}))
        return;
    changeHosts({}, {job});
}

void AgentTasksWidget::changeHosts(const QStringList &addAgents, const QStringList &removeJobs)
{
    QJsonObject body;
    if (!addAgents.isEmpty())
        body.insert(QStringLiteral("add"), QJsonArray::fromStringList(addAgents));
    if (!removeJobs.isEmpty())
        body.insert(QStringLiteral("remove"), QJsonArray::fromStringList(removeJobs));
    const QString runId = m_runId;
    m_connection->request("PATCH", QStringLiteral("/agents/runs/%1/hosts").arg(runId), body, {}, this,
                          [this, runId](const ApiResult &result) {
                              if (!result.ok) {
                                  showStatus(result.message, true);
                                  emit hostsChanged(false, result.message);
                                  return;
                              }
                              const QJsonObject data = result.object();
                              QString text = QStringLiteral("Хосты запуска: добавлено %1, убрано %2.")
                                                 .arg(data.value(QStringLiteral("added")).toInt())
                                                 .arg(data.value(QStringLiteral("removed")).toInt());
                              for (const QJsonValue &value : data.value(QStringLiteral("skipped")).toArray()) {
                                  const QJsonObject skip = value.toObject();
                                  const QString name = skip.value(QStringLiteral("host_name")).toString();
                                  text += name.isEmpty() ? QStringLiteral(" %1.").arg(skip.value(QStringLiteral("reason")).toString())
                                                         : QStringLiteral(" %1: %2.").arg(name, skip.value(QStringLiteral("reason")).toString());
                              }
                              showStatus(text);
                              emit hostsChanged(true, text);
                              if (runId == m_runId)
                                  loadRun(runId);
                              loadRuns();
                          });
}

} // namespace dno
