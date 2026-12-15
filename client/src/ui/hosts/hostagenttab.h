#pragma once

// Вкладка «Агент» окна свойств хоста: агент хоста (core/agents/), последняя связь, интерфейсы (MAC и
// адреса) из отчёта, отметка «Агент обновляет адрес и MAC» (`PATCH /agents/{id}`), привязка агента к
// этому хосту, отвязка и замена. Действия применяются сразу, без «OK» окна. Данные - `GET /agents`,
// перечитывание по событиям `agents.changed` и `hosts.changed`. Действия - только с правами машины
// (сервер агентов - объект системного runtime).

#include "core/apiresult.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QWidget>

class QCheckBox;
class QComboBox;
class QFormLayout;
class QLabel;
class QPushButton;

namespace dno {

class CoreConnection;

namespace agents {
// Агент, привязанный к хосту iid, или пустой объект.
QJsonObject hostAgent(const QJsonArray &items, const QString &iid);
// Агенты, которых можно привязать к хосту: сначала с подсказкой этого хоста (MAC, адрес, имя), затем
// остальные не привязанные; отклонённые - в конце. Подпись - имя машины, адрес и причина.
struct BindChoice {
    QString agentId;
    QString label;
    bool suggested = false;
};
QList<BindChoice> bindChoices(const QJsonArray &items, const QString &iid);
} // namespace agents

class HostAgentTab : public QWidget
{
    Q_OBJECT

public:
    HostAgentTab(CoreConnection *connection, const QString &iid, QWidget *parent = nullptr);

    void reload();
    // Применить документ `GET /agents` (тесты - без ядра).
    void applyDocument(const QJsonObject &document);

    void bind(const QString &agentId, bool replace = false);
    void unbind();
    void setUpdateHost(bool enabled);
    void setAllowJobs(bool enabled);

    QString agentId() const { return m_agent.value(QStringLiteral("agent_id")).toString(); }
    QLabel *stateLabel() const { return m_state; }
    QComboBox *choiceCombo() const { return m_choices; }
    QPushButton *bindButton() const { return m_bind; }
    QPushButton *unbindButton() const { return m_unbind; }
    QCheckBox *updateHostCheck() const { return m_updateHost; }
    QCheckBox *allowJobsCheck() const { return m_allowJobs; }
    QLabel *errorLabel() const { return m_error; }
    // Без окон вопросов (тесты): замена агента хоста подтверждается сама.
    void setQuiet(bool quiet) { m_quiet = quiet; }

signals:
    void operationFinished(bool ok, const QString &message);

private:
    void finish(const ApiResult &result);
    void updateButtons();

    CoreConnection *m_connection;
    QString m_iid;
    QJsonObject m_agent;
    double m_now = 0;
    bool m_quiet = false;
    QLabel *m_state = nullptr;
    QFormLayout *m_form = nullptr;
    QLabel *m_machine = nullptr;
    QLabel *m_version = nullptr;
    QLabel *m_address = nullptr;
    QLabel *m_interfaces = nullptr;
    QLabel *m_seen = nullptr;
    QWidget *m_details = nullptr;
    QCheckBox *m_updateHost = nullptr;
    QCheckBox *m_allowJobs = nullptr;
    QComboBox *m_choices = nullptr;
    QPushButton *m_bind = nullptr;
    QPushButton *m_unbind = nullptr;
    QLabel *m_error = nullptr;
};

} // namespace dno
