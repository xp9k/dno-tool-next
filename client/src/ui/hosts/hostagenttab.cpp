#include "ui/hosts/hostagenttab.h"

#include "core/coreconnection.h"
#include "ui/settings/agentsdialog.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDateTime>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QMessageBox>
#include <QPushButton>
#include <QSet>
#include <QVBoxLayout>

namespace dno {

namespace agents {

QJsonObject hostAgent(const QJsonArray &items, const QString &iid)
{
    for (const QJsonValue &value : items) {
        const QJsonObject item = value.toObject();
        if (!iid.isEmpty() && item.value(QStringLiteral("host_iid")).toString() == iid
            && item.value(QStringLiteral("state")).toString() == QLatin1String("approved"))
            return item;
    }
    return {};
}

QList<BindChoice> bindChoices(const QJsonArray &items, const QString &iid)
{
    QList<BindChoice> suggested, others, rejected;
    for (const QJsonValue &value : items) {
        const QJsonObject item = value.toObject();
        const QString state = item.value(QStringLiteral("state")).toString();
        if (state == QLatin1String("approved"))
            continue;
        BindChoice choice;
        choice.agentId = item.value(QStringLiteral("agent_id")).toString();
        QString name = item.value(QStringLiteral("hostname")).toString();
        if (name.isEmpty())
            name = choice.agentId;
        const QString address = item.value(QStringLiteral("address")).toString();
        choice.label = address.isEmpty() ? name : QStringLiteral("%1 (%2)").arg(name, address);
        for (const QJsonValue &hint : item.value(QStringLiteral("suggestions")).toArray()) {
            const QJsonObject suggestion = hint.toObject();
            if (suggestion.value(QStringLiteral("iid")).toString() == iid) {
                choice.suggested = true;
                choice.label += QStringLiteral(": ") + reasonText(suggestion.value(QStringLiteral("reason")).toString());
                break;
            }
        }
        if (state == QLatin1String("rejected")) {
            choice.label += QStringLiteral(", отклонён");
            rejected.append(choice);
        } else {
            (choice.suggested ? suggested : others).append(choice);
        }
    }
    return suggested + others + rejected;
}

} // namespace agents

namespace {

QString timeText(double seconds)
{
    if (seconds <= 0)
        return QStringLiteral("нет");
    return QDateTime::fromMSecsSinceEpoch(qint64(seconds * 1000)).toString(QStringLiteral("dd.MM.yyyy HH:mm:ss"));
}

QLabel *valueLabel()
{
    auto *label = new QLabel;
    label->setTextInteractionFlags(Qt::TextSelectableByMouse);
    label->setWordWrap(true);
    return label;
}

} // namespace

HostAgentTab::HostAgentTab(CoreConnection *connection, const QString &iid, QWidget *parent)
    : QWidget(parent), m_connection(connection), m_iid(iid)
{
    auto *layout = new QVBoxLayout(this);
    m_state = new QLabel(QStringLiteral("Загрузка..."));
    m_state->setStyleSheet(QStringLiteral("font-weight: bold;"));
    m_state->setWordWrap(true);
    layout->addWidget(m_state);

    m_details = new QWidget;
    auto *details = new QVBoxLayout(m_details);
    details->setContentsMargins(0, 0, 0, 0);
    m_form = new QFormLayout;
    m_form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    m_machine = valueLabel();
    m_version = valueLabel();
    m_address = valueLabel();
    m_interfaces = valueLabel();
    m_seen = valueLabel();
    m_form->addRow(QStringLiteral("Имя машины:"), m_machine);
    m_form->addRow(QStringLiteral("Версия агента:"), m_version);
    m_form->addRow(QStringLiteral("Адрес отчётов:"), m_address);
    m_form->addRow(QStringLiteral("Интерфейсы:"), m_interfaces);
    m_form->addRow(QStringLiteral("Последняя связь:"), m_seen);
    details->addLayout(m_form);
    m_updateHost = new QCheckBox(QStringLiteral("Агент обновляет адрес и MAC хоста"));
    m_updateHost->setToolTip(QStringLiteral(
        "По отчётам агента запись хоста следует за его адресом (только IP, без NAT, не занятый другим хостом) и MAC.\n"
        "Применяется сразу."));
    connect(m_updateHost, &QCheckBox::clicked, this, &HostAgentTab::setUpdateHost);
    details->addWidget(m_updateHost);
    m_allowJobs = new QCheckBox(QStringLiteral("Агент выполняет задачи"));
    m_allowJobs->setToolTip(QStringLiteral(
        "Агент получает от ядра задачи, подписанные ключом ядра, и выполняет их шаги SSH от root. Включайте только "
        "для хостов, которыми управляет оператор. Задачи запускаются в окне «Агенты хостов», вкладка «Задачи».\n"
        "Применяется сразу."));
    connect(m_allowJobs, &QCheckBox::clicked, this, &HostAgentTab::setAllowJobs);
    details->addWidget(m_allowJobs);
    layout->addWidget(m_details);
    layout->addStretch(1);

    auto *group = new QGroupBox(QStringLiteral("Привязка"));
    auto *bindRow = new QHBoxLayout(group);
    m_choices = new QComboBox;
    m_choices->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    m_choices->setMinimumContentsLength(20);
    m_choices->setToolTip(QStringLiteral("Агенты без хоста: сначала те, что похожи на этот хост (MAC, адрес, имя)"));
    bindRow->addWidget(m_choices, 1);
    m_bind = new QPushButton(QStringLiteral("Привязать"));
    connect(m_bind, &QPushButton::clicked, this, [this] { bind(m_choices->currentData().toString()); });
    bindRow->addWidget(m_bind);
    m_unbind = new QPushButton(QStringLiteral("Отвязать"));
    m_unbind->setToolTip(QStringLiteral("Агент снова ждёт одобрения, его отчёты хост не меняют"));
    connect(m_unbind, &QPushButton::clicked, this, &HostAgentTab::unbind);
    bindRow->addWidget(m_unbind);
    layout->addWidget(group);

    m_error = new QLabel;
    m_error->setWordWrap(true);
    m_error->setStyleSheet(QStringLiteral("color: #d1242f;"));
    m_error->hide();
    layout->addWidget(m_error);

    connect(connection, &CoreConnection::eventReceived, this, [this](const QJsonObject &event) {
        const QString type = event.value(QStringLiteral("type")).toString();
        if (type == QLatin1String("agents.changed") || type == QLatin1String("hosts.changed"))
            reload();
    });
    applyDocument({});
    reload();
}

void HostAgentTab::reload()
{
    if (m_iid.isEmpty())
        return;
    m_connection->get(QStringLiteral("/agents"), this, [this](const ApiResult &result) {
        if (!result.ok) {
            m_state->setText(result.message);
            return;
        }
        applyDocument(result.object());
    });
}

void HostAgentTab::applyDocument(const QJsonObject &document)
{
    const QJsonArray items = document.value(QStringLiteral("items")).toArray();
    m_now = document.value(QStringLiteral("now")).toDouble(double(QDateTime::currentSecsSinceEpoch()));
    m_agent = agents::hostAgent(items, m_iid);
    const bool bound = !m_agent.isEmpty();
    if (bound) {
        const QString state = agents::stateText(m_agent, m_now);
        const bool online = m_agent.value(QStringLiteral("online")).toBool();
        m_state->setText(QStringLiteral("Агент привязан: %1").arg(state));
        m_state->setStyleSheet(online ? QStringLiteral("font-weight: bold; color: #27ae60;")
                                      : QStringLiteral("font-weight: bold; color: #c0392b;"));
        m_machine->setText(m_agent.value(QStringLiteral("hostname")).toString());
        QString version = m_agent.value(QStringLiteral("version")).toString();
        if (m_agent.value(QStringLiteral("outdated")).toBool())
            version += QStringLiteral(" (устарел: обновите пакет dno-agent)");
        m_version->setText(version);
        m_address->setText(m_agent.value(QStringLiteral("address")).toString());
        QStringList interfaces;
        for (const QJsonValue &value : m_agent.value(QStringLiteral("interfaces")).toArray()) {
            const QJsonObject item = value.toObject();
            QStringList parts;
            for (const QString &key : {QStringLiteral("address"), QStringLiteral("mac")}) {
                const QString text = item.value(key).toString();
                if (!text.isEmpty())
                    parts << text;
            }
            interfaces << QStringLiteral("%1: %2").arg(item.value(QStringLiteral("name")).toString(),
                                                       parts.join(QStringLiteral(", ")));
        }
        m_interfaces->setText(interfaces.join(QLatin1Char('\n')));
        m_seen->setText(timeText(m_agent.value(QStringLiteral("last_seen")).toDouble()));
        m_updateHost->setChecked(m_agent.value(QStringLiteral("update_host")).toBool());
        m_allowJobs->setChecked(m_agent.value(QStringLiteral("allow_jobs")).toBool());
    } else {
        m_state->setText(QStringLiteral("К хосту не привязан агент. Привяжите агента из списка ниже или "
                                        "установите его мастером настройки (сервис «Агент»)."));
        m_state->setStyleSheet(QStringLiteral("font-weight: bold;"));
        m_updateHost->setChecked(false);
        m_allowJobs->setChecked(false);
    }
    m_details->setVisible(bound);

    const QString current = m_choices->currentData().toString();
    m_choices->clear();
    for (const agents::BindChoice &choice : agents::bindChoices(items, m_iid))
        m_choices->addItem(choice.label, choice.agentId);
    const int index = m_choices->findData(current);
    if (index >= 0)
        m_choices->setCurrentIndex(index);
    updateButtons();
}

void HostAgentTab::updateButtons()
{
    const bool manage = m_connection->canManageMachine();
    const bool bound = !agentId().isEmpty();
    m_choices->setEnabled(manage && m_choices->count() > 0);
    m_bind->setEnabled(manage && m_choices->count() > 0);
    m_bind->setText(bound ? QStringLiteral("Заменить") : QStringLiteral("Привязать"));
    m_unbind->setEnabled(manage && bound);
    m_updateHost->setEnabled(manage && bound);
    m_allowJobs->setEnabled(manage && bound);
    if (!manage)
        m_bind->setToolTip(QStringLiteral("Нужны права администратора машины"));
}

void HostAgentTab::bind(const QString &agentId, bool replace)
{
    if (agentId.isEmpty())
        return;
    // Замена агента хоста: прежний уходит в ожидающие.
    if (!replace && !this->agentId().isEmpty()) {
        if (!m_quiet
            && QMessageBox::question(this, QStringLiteral("Агент хоста"),
                                     QStringLiteral("У хоста уже есть агент. Заменить его выбранным? "
                                                    "Прежний агент будет ждать одобрения."))
                   != QMessageBox::Yes)
            return;
        replace = true;
    }
    const QJsonObject body{{QStringLiteral("host_iid"), m_iid}, {QStringLiteral("replace"), replace}};
    m_bind->setEnabled(false);
    m_connection->request("POST", QStringLiteral("/agents/%1/approve").arg(agentId), body, {}, this,
                          [this](const ApiResult &result) { finish(result); });
}

void HostAgentTab::setUpdateHost(bool enabled)
{
    const QString id = agentId();
    if (id.isEmpty())
        return;
    m_updateHost->setEnabled(false);
    m_connection->request("PATCH", QStringLiteral("/agents/%1").arg(id), QJsonObject{{QStringLiteral("update_host"), enabled}},
                          {}, this, [this](const ApiResult &result) { finish(result); });
}

void HostAgentTab::setAllowJobs(bool enabled)
{
    const QString id = agentId();
    if (id.isEmpty())
        return;
    m_allowJobs->setEnabled(false);
    m_connection->request("PATCH", QStringLiteral("/agents/%1").arg(id), QJsonObject{{QStringLiteral("allow_jobs"), enabled}},
                          {}, this, [this](const ApiResult &result) { finish(result); });
}

void HostAgentTab::unbind()
{
    const QString id = agentId();
    if (id.isEmpty())
        return;
    m_unbind->setEnabled(false);
    m_connection->request("POST", QStringLiteral("/agents/%1/unbind").arg(id), QJsonObject{}, {}, this,
                          [this](const ApiResult &result) { finish(result); });
}

void HostAgentTab::finish(const ApiResult &result)
{
    if (result.ok) {
        m_error->hide();
    } else {
        m_error->setText(result.message);
        m_error->show();
    }
    emit operationFinished(result.ok, result.message);
    reload();
}

} // namespace dno
