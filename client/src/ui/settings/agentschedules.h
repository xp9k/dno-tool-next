#pragma once

// Когда выполнить задачу на агентах: однократно (сразу), в заданное время или периодически (через интервал или по дням
// недели). Панель `AgentWhenPanel` стоит в окне выбора хостов и задачи (`AgentRunDialog`); запланированные и
// периодические задачи - расписания ядра (`/agents/schedules`), их строки идут над запусками вкладки «Задачи».

#include <QJsonArray>
#include <QJsonObject>
#include <QWidget>

class QCheckBox;
class QComboBox;
class QDateTimeEdit;
class QLabel;
class QSpinBox;
class QStackedWidget;
class QTimeEdit;

namespace dno {

namespace agentschedules {
// Правило расписания строкой: «В заданное время: 18.12.2026 03:00», «Каждые 30 мин», «По будням в 08:00», «Пн, Ср в 03:00».
QString ruleText(const QJsonObject &schedule);
// Дни недели (1 - понедельник) строкой: «Каждый день», «По будням», «Пн, Ср, Пт».
QString daysText(const QJsonArray &days);
// Интервал в минутах строкой: «Каждые 30 мин», «Каждый час», «Каждые 2 сут».
QString everyText(int minutes);
} // namespace agentschedules

class AgentWhenPanel : public QWidget
{
    Q_OBJECT

public:
    enum Mode { Now, Once, Periodic };

    explicit AgentWhenPanel(QWidget *parent = nullptr);

    // Правка расписания: «Однократно» недоступно, поля - из расписания.
    void setSchedule(const QJsonObject &schedule);
    Mode mode() const;
    void setMode(Mode mode);
    // Поля запроса: wait_min и для расписаний kind (once, interval, weekly), run_at | every_min | at_time и weekdays,
    // enabled.
    QJsonObject values() const;

    QComboBox *modeCombo() const { return m_mode; }
    QDateTimeEdit *onceEdit() const { return m_once; }
    QComboBox *kindCombo() const { return m_kind; }
    QSpinBox *everySpin() const { return m_every; }
    QComboBox *unitCombo() const { return m_unit; }
    QTimeEdit *timeEdit() const { return m_time; }
    QCheckBox *dayCheck(int day) const { return m_days.value(day - 1); }
    QCheckBox *limitCheck() const { return m_limit; }
    QSpinBox *waitSpin() const { return m_wait; }
    QCheckBox *enabledCheck() const { return m_enabled; }

signals:
    void modeChanged(AgentWhenPanel::Mode mode);

private:
    void apply();
    void applyUnit();
    void updateDeadline();
    // Последний отмеченный день не снимается: правило без дней не сохранить.
    void keepOneDay(QCheckBox *changed);

    QComboBox *m_mode = nullptr;
    QStackedWidget *m_pages = nullptr;
    QDateTimeEdit *m_once = nullptr;
    QComboBox *m_kind = nullptr;
    QStackedWidget *m_periodic = nullptr;
    QSpinBox *m_every = nullptr;
    QComboBox *m_unit = nullptr;
    QTimeEdit *m_time = nullptr;
    QList<QCheckBox *> m_days;
    QCheckBox *m_limit = nullptr;
    QSpinBox *m_wait = nullptr;
    QLabel *m_deadline = nullptr;
    QCheckBox *m_enabled = nullptr;
};

} // namespace dno
