#include "ui/settings/agentschedules.h"
#include "ui/common/hintlabel.h"

#include <algorithm>

#include <QCheckBox>
#include <QComboBox>
#include <QDateTime>
#include <QDateTimeEdit>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QStackedWidget>
#include <QTimer>
#include <QVBoxLayout>

namespace dno {

namespace agentschedules {

QString everyText(int minutes)
{
    if (minutes > 0 && minutes % 1440 == 0)
        return minutes == 1440 ? QStringLiteral("Раз в сутки") : QStringLiteral("Каждые %1 сут").arg(minutes / 1440);
    if (minutes > 0 && minutes % 60 == 0)
        return minutes == 60 ? QStringLiteral("Каждый час") : QStringLiteral("Каждые %1 ч").arg(minutes / 60);
    return QStringLiteral("Каждые %1 мин").arg(minutes);
}

QString daysText(const QJsonArray &days)
{
    static const QStringList names{QStringLiteral("Пн"), QStringLiteral("Вт"), QStringLiteral("Ср"), QStringLiteral("Чт"),
                                   QStringLiteral("Пт"), QStringLiteral("Сб"), QStringLiteral("Вс")};
    QList<int> list;
    for (const QJsonValue &value : days)
        if (value.toInt() >= 1 && value.toInt() <= 7 && !list.contains(value.toInt()))
            list << value.toInt();
    std::sort(list.begin(), list.end());
    if (list.size() == 7)
        return QStringLiteral("Каждый день");
    if (list == QList<int>{1, 2, 3, 4, 5})
        return QStringLiteral("По будням");
    if (list == QList<int>{6, 7})
        return QStringLiteral("По выходным");
    QStringList parts;
    for (int day : list)
        parts << names.at(day - 1);
    return parts.join(QStringLiteral(", "));
}

QString ruleText(const QJsonObject &schedule)
{
    const QString kind = schedule.value(QStringLiteral("kind")).toString();
    if (kind == QLatin1String("once"))
        return QStringLiteral("В заданное время: %1").arg(
            QDateTime::fromMSecsSinceEpoch(qint64(schedule.value(QStringLiteral("run_at")).toDouble() * 1000))
                .toString(QStringLiteral("dd.MM.yyyy HH:mm")));
    if (kind == QLatin1String("interval"))
        return everyText(schedule.value(QStringLiteral("every_min")).toInt());
    return QStringLiteral("%1 в %2").arg(daysText(schedule.value(QStringLiteral("weekdays")).toArray()),
                                         schedule.value(QStringLiteral("at_time")).toString());
}

} // namespace agentschedules

namespace {

// Множители единиц интервала (минуты) и пределы поля в этих единицах: всего от 5 минут до 30 суток.
constexpr int UnitMinutes[] = {1, 60, 1440};
constexpr int UnitMin[] = {5, 1, 1};
constexpr int UnitMax[] = {43200, 720, 30};

// Ближайший целый час через час: срок по умолчанию для «В заданное время».
QDateTime defaultOnce()
{
    QDateTime next = QDateTime::currentDateTime().addSecs(3600);
    next.setTime(QTime(next.time().hour(), 0));
    return next;
}

} // namespace

AgentWhenPanel::AgentWhenPanel(QWidget *parent) : QWidget(parent)
{
    auto *form = new QFormLayout(this);
    form->setContentsMargins(0, 0, 0, 0);
    auto *modeRow = new QWidget;
    auto *modeLayout = new QHBoxLayout(modeRow);
    modeLayout->setContentsMargins(0, 0, 0, 0);
    m_mode = new QComboBox;
    m_mode->addItem(QStringLiteral("Однократно"), int(Now));
    m_mode->addItem(QStringLiteral("В заданное время"), int(Once));
    m_mode->addItem(QStringLiteral("Периодически"), int(Periodic));
    modeLayout->addWidget(m_mode);

    // Поля выбранного вида - в той же строке.
    m_pages = new QStackedWidget;
    m_pages->addWidget(new QWidget);
    m_once = new QDateTimeEdit(defaultOnce());
    m_once->setDisplayFormat(QStringLiteral("dd.MM.yyyy HH:mm"));
    m_once->setCalendarPopup(true);
    m_once->setToolTip(QStringLiteral("Время компьютера, на котором работает ядро"));
    auto *oncePage = new QWidget;
    auto *onceLayout = new QHBoxLayout(oncePage);
    onceLayout->setContentsMargins(0, 0, 0, 0);
    onceLayout->addWidget(m_once);
    onceLayout->addStretch(1);
    m_pages->addWidget(oncePage);

    auto *periodicPage = new QWidget;
    auto *periodicLayout = new QHBoxLayout(periodicPage);
    periodicLayout->setContentsMargins(0, 0, 0, 0);
    m_kind = new QComboBox;
    m_kind->addItem(QStringLiteral("по дням недели"), QStringLiteral("weekly"));
    m_kind->addItem(QStringLiteral("через интервал"), QStringLiteral("interval"));
    periodicLayout->addWidget(m_kind);
    m_periodic = new QStackedWidget;
    auto *weekly = new QWidget;
    auto *weeklyLayout = new QHBoxLayout(weekly);
    weeklyLayout->setContentsMargins(0, 0, 0, 0);
    weeklyLayout->addWidget(new QLabel(QStringLiteral("в")));
    m_time = new QTimeEdit(QTime(8, 0));
    m_time->setDisplayFormat(QStringLiteral("HH:mm"));
    m_time->setToolTip(QStringLiteral("Время компьютера, на котором работает ядро"));
    weeklyLayout->addWidget(m_time);
    const QStringList names{QStringLiteral("Пн"), QStringLiteral("Вт"), QStringLiteral("Ср"), QStringLiteral("Чт"),
                            QStringLiteral("Пт"), QStringLiteral("Сб"), QStringLiteral("Вс")};
    for (int day = 0; day < 7; ++day) {
        auto *check = new QCheckBox(names.at(day));
        check->setChecked(day < 5);
        connect(check, &QCheckBox::toggled, this, [this, check] { keepOneDay(check); });
        m_days << check;
        weeklyLayout->addWidget(check);
    }
    weeklyLayout->addStretch(1);
    m_periodic->addWidget(weekly);
    auto *interval = new QWidget;
    auto *intervalLayout = new QHBoxLayout(interval);
    intervalLayout->setContentsMargins(0, 0, 0, 0);
    intervalLayout->addWidget(new QLabel(QStringLiteral("каждые")));
    m_every = new QSpinBox;
    m_every->setRange(UnitMin[1], UnitMax[1]);
    m_every->setValue(1);
    intervalLayout->addWidget(m_every);
    m_unit = new QComboBox;
    m_unit->addItems({QStringLiteral("мин"), QStringLiteral("ч"), QStringLiteral("сут")});
    m_unit->setCurrentIndex(1);
    intervalLayout->addWidget(m_unit);
    intervalLayout->addStretch(1);
    m_periodic->addWidget(interval);
    periodicLayout->addWidget(m_periodic, 1);
    m_pages->addWidget(periodicPage);
    modeLayout->addWidget(m_pages, 1);
    form->addRow(QStringLiteral("Выполнить:"), modeRow);

    auto *waitRow = new QWidget;
    auto *waitLayout = new QHBoxLayout(waitRow);
    waitLayout->setContentsMargins(0, 0, 0, 0);
    m_limit = new QCheckBox(QStringLiteral("Ограничить время получения"));
    waitLayout->addWidget(m_limit);
    m_wait = new QSpinBox;
    m_wait->setRange(1, 1440);
    m_wait->setValue(15);
    m_wait->setSuffix(QStringLiteral(" мин"));
    m_wait->setToolTip(QStringLiteral(
        "От 1 минуты до суток. Если ядро или хост были выключены, после этого срока задание уже не запустится."));
    waitLayout->addWidget(m_wait);
    m_enabled = new QCheckBox(QStringLiteral("Расписание включено"));
    m_enabled->setChecked(true);
    waitLayout->addSpacing(16);
    waitLayout->addWidget(m_enabled);
    waitLayout->addStretch(1);
    form->addRow(waitRow);
    m_deadline = new HintLabel(QString());
    m_deadline->setObjectName(QStringLiteral("agentDeadline"));
    form->addRow(m_deadline);
    connect(m_limit, &QCheckBox::toggled, this, &AgentWhenPanel::updateDeadline);
    connect(m_wait, &QSpinBox::valueChanged, this, &AgentWhenPanel::updateDeadline);
    connect(m_once, &QDateTimeEdit::dateTimeChanged, this, &AgentWhenPanel::updateDeadline);
    auto *clock = new QTimer(this);
    connect(clock, &QTimer::timeout, this, [this] {
        if (mode() == Now && m_limit->isChecked() && isVisible())
            updateDeadline();
    });
    clock->start(1000);

    connect(m_mode, &QComboBox::currentIndexChanged, this, [this] {
        apply();
        emit modeChanged(mode());
    });
    connect(m_kind, &QComboBox::currentIndexChanged, this, &AgentWhenPanel::apply);
    connect(m_unit, &QComboBox::currentIndexChanged, this, &AgentWhenPanel::applyUnit);
    apply();
}

AgentWhenPanel::Mode AgentWhenPanel::mode() const
{
    return Mode(m_mode->currentData().toInt());
}

void AgentWhenPanel::setMode(Mode mode)
{
    const int index = m_mode->findData(int(mode));
    if (index >= 0)
        m_mode->setCurrentIndex(index);
}

void AgentWhenPanel::apply()
{
    const Mode current = mode();
    m_pages->setCurrentIndex(int(current));
    m_periodic->setCurrentIndex(m_kind->currentData().toString() == QLatin1String("interval") ? 1 : 0);
    m_enabled->setVisible(current == Periodic);
    updateDeadline();
}

void AgentWhenPanel::updateDeadline()
{
    m_wait->setVisible(m_limit->isChecked());
    if (!m_limit->isChecked()) {
        m_deadline->setText(QStringLiteral("Задание останется в очереди до подключения агента или отмены."));
        return;
    }
    QString text;
    if (mode() == Periodic) {
        text = QStringLiteral("Агент должен принять задание в течение %1 мин после каждого запуска по расписанию.")
                   .arg(m_wait->value());
    } else {
        const bool now = mode() == Now;
        const QDateTime start = now ? QDateTime::currentDateTime() : m_once->dateTime();
        const QString end = start.addSecs(m_wait->value() * 60).toString(QStringLiteral("dd.MM.yyyy HH:mm"));
        text = now ? QStringLiteral("Если отправить сейчас, агент должен принять задание до %1.").arg(end)
                   : QStringLiteral("Агент должен принять задание до %1.").arg(end);
    }
    text += QStringLiteral(" Агент проверяет срок по своим часам. Начатая задача продолжит выполняться.");
    if (m_deadline->text() != text)
        m_deadline->setText(text);
}

void AgentWhenPanel::applyUnit()
{
    const int unit = std::clamp(m_unit->currentIndex(), 0, 2);
    m_every->setRange(UnitMin[unit], UnitMax[unit]);
}

void AgentWhenPanel::keepOneDay(QCheckBox *changed)
{
    if (changed->isChecked())
        return;
    for (QCheckBox *check : std::as_const(m_days))
        if (check->isChecked())
            return;
    const QSignalBlocker blocker(changed);
    changed->setChecked(true);
}

void AgentWhenPanel::setSchedule(const QJsonObject &schedule)
{
    // Расписание не превращается в однократный запуск: для этого есть «Выполнить сейчас».
    const int now = m_mode->findData(int(Now));
    if (now >= 0)
        m_mode->removeItem(now);
    const QString kind = schedule.value(QStringLiteral("kind")).toString();
    setMode(kind == QLatin1String("once") ? Once : Periodic);
    m_kind->setCurrentIndex(kind == QLatin1String("interval") ? 1 : 0);
    const double runAt = schedule.value(QStringLiteral("run_at")).toDouble();
    if (runAt > 0)
        m_once->setDateTime(QDateTime::fromMSecsSinceEpoch(qint64(runAt * 1000)));
    const int every = schedule.value(QStringLiteral("every_min")).toInt();
    if (every > 0) {
        const int unit = every % 1440 == 0 ? 2 : (every % 60 == 0 ? 1 : 0);
        m_unit->setCurrentIndex(unit);
        applyUnit();
        m_every->setValue(every / UnitMinutes[unit]);
    }
    const QTime time = QTime::fromString(schedule.value(QStringLiteral("at_time")).toString(), QStringLiteral("HH:mm"));
    if (time.isValid())
        m_time->setTime(time);
    const QJsonArray days = schedule.value(QStringLiteral("weekdays")).toArray();
    if (!days.isEmpty()) {
        for (int day = 0; day < 7; ++day) {
            const QSignalBlocker blocker(m_days.at(day));
            m_days.at(day)->setChecked(days.contains(day + 1));
        }
    }
    const int wait = schedule.value(QStringLiteral("wait_min")).toInt();
    m_limit->setChecked(wait > 0);
    m_wait->setValue(wait > 0 ? wait : 15);
    if (schedule.contains(QStringLiteral("enabled")))
        m_enabled->setChecked(schedule.value(QStringLiteral("enabled")).toBool());
    apply();
}

QJsonObject AgentWhenPanel::values() const
{
    QJsonObject out{{QStringLiteral("wait_min"), m_limit->isChecked() ? m_wait->value() : 0}};
    const Mode current = mode();
    if (current == Now)
        return out;
    if (current == Once) {
        out.insert(QStringLiteral("kind"), QStringLiteral("once"));
        out.insert(QStringLiteral("run_at"), double(m_once->dateTime().toSecsSinceEpoch()));
        out.insert(QStringLiteral("enabled"), true);
        return out;
    }
    const QString kind = m_kind->currentData().toString();
    out.insert(QStringLiteral("kind"), kind);
    out.insert(QStringLiteral("enabled"), m_enabled->isChecked());
    if (kind == QLatin1String("interval")) {
        out.insert(QStringLiteral("every_min"), m_every->value() * UnitMinutes[std::clamp(m_unit->currentIndex(), 0, 2)]);
    } else {
        out.insert(QStringLiteral("at_time"), m_time->time().toString(QStringLiteral("HH:mm")));
        QJsonArray days;
        for (int day = 0; day < 7; ++day)
            if (m_days.at(day)->isChecked())
                days.append(day + 1);
        out.insert(QStringLiteral("weekdays"), days);
    }
    return out;
}

} // namespace dno
