#include "ui/common/recoverystate.h"

#include "protocol/recovery.h"

#include <QDateTime>
#include <QJsonArray>
#include <QRegularExpression>
#include <QStringList>

namespace dno::recoverystate {

namespace {
QString str(const QJsonObject &object, const char *key)
{
    return object.value(QLatin1String(key)).toString();
}
} // namespace

QString bootText(const QString &boot)
{
    if (boot == QLatin1String("job"))
        return QStringLiteral("загружен для задания");
    if (boot == QLatin1String("operator"))
        return QStringLiteral("загружен оператором");
    if (boot == QLatin1String("manual"))
        return QStringLiteral("загружен вручную");
    return {};
}

QString activityText(const QString &activity, const QString &leaving)
{
    if (leaving == QLatin1String("reboot"))
        return QStringLiteral("перезагружается");
    if (leaving == QLatin1String("poweroff"))
        return QStringLiteral("выключается");
    if (leaving == QLatin1String("iso"))
        return QStringLiteral("загружает установщик с ISO");
    if (!leaving.isEmpty())
        return QStringLiteral("завершает работу");
    if (activity == QLatin1String("menu"))
        return QStringLiteral("главное меню консоли");
    if (activity == QLatin1String("locked"))
        return QStringLiteral("консоль ждёт пароль");
    if (activity == QLatin1String("operator"))
        return QStringLiteral("управляется с сервера");
    if (activity == QLatin1String("job"))
        return QStringLiteral("выполняет задание");
    if (activity == QLatin1String("install"))
        return QStringLiteral("установка системы с ISO");
    if (activity == QLatin1String("images"))
        return QStringLiteral("образы дисков");
    if (activity == QLatin1String("disks"))
        return QStringLiteral("работа с дисками");
    if (activity == QLatin1String("efi"))
        return QStringLiteral("загрузка EFI");
    if (activity == QLatin1String("grub"))
        return QStringLiteral("меню GRUB");
    if (activity == QLatin1String("smart"))
        return QStringLiteral("проверка дисков (SMART)");
    if (activity == QLatin1String("network"))
        return QStringLiteral("настройка сети");
    if (activity == QLatin1String("cleanup"))
        return QStringLiteral("очистка журналов и копий");
    return {};
}

QString jobStateText(const QString &state)
{
    if (state == QLatin1String("scheduled"))
        return QStringLiteral("запланировано");
    if (state == QLatin1String("rebooting"))
        return QStringLiteral("перезагрузка в DNO Recovery");
    if (state == QLatin1String("checking"))
        return QStringLiteral("проверка разметки");
    if (state == QLatin1String("running"))
        return QStringLiteral("выполняется");
    if (state == QLatin1String("done"))
        return QStringLiteral("выполнено");
    if (state == QLatin1String("failed"))
        return QStringLiteral("ошибка");
    if (state == QLatin1String("interrupted"))
        return QStringLiteral("прервано");
    if (state == QLatin1String("expired"))
        return QStringLiteral("не началось");
    if (state == QLatin1String("cancelled"))
        return QStringLiteral("ожидание отменено");
    return state;
}

bool jobActive(const QString &state)
{
    return recovery::jobActiveStates.contains(state);
}

bool jobProblem(const QString &state)
{
    return recovery::jobProblemStates.contains(state);
}

QString jobProgressText(const QJsonObject &job)
{
    const int step = job.value(QStringLiteral("step")).toInt(-1);
    const int total = job.value(QStringLiteral("total")).toInt();
    if (step < 0 || total <= 0)
        return {};
    QString text = str(job, "text");
    if (text.isEmpty()) {
        const auto steps = job.value(QStringLiteral("steps")).toArray();
        if (step < steps.size())
            text = steps.at(step).toObject().value(QStringLiteral("text")).toString();
    }
    const QString head = QStringLiteral("шаг %1 из %2").arg(step + 1).arg(total);
    return text.isEmpty() ? head : head + QStringLiteral(": ") + text;
}

QString jobLogText(const QJsonObject &job, const QJsonArray &lines)
{
    const auto when = [](const QJsonValue &seconds) {
        return QDateTime::fromSecsSinceEpoch(qint64(seconds.toDouble())).toString(QStringLiteral("dd.MM.yyyy HH:mm"));
    };
    QStringList out;
    out << QStringLiteral("Задание %1").arg(str(job, "id"));
    QString created = QStringLiteral("Создано: %1").arg(when(job.value(QStringLiteral("created"))));
    if (!str(job, "author").isEmpty())
        created += QStringLiteral(", автор: %1").arg(str(job, "author"));
    out << created;
    QString state = QStringLiteral("Состояние: %1").arg(jobStateText(str(job, "state")));
    if (job.value(QStringLiteral("finished")).toDouble() > 0)
        state += QStringLiteral(" (%1)").arg(when(job.value(QStringLiteral("finished"))));
    if (!str(job, "error").isEmpty())
        state += QStringLiteral(": ") + str(job, "error");
    out << state;
    const QJsonArray steps = job.value(QStringLiteral("steps")).toArray();
    if (!steps.isEmpty()) {
        out << QString() << QStringLiteral("Шаги:");
        for (const QJsonValue &value : steps) {
            const QJsonObject step = value.toObject();
            const QString state = str(step, "state");
            const QString mark = state == QLatin1String("done")      ? QStringLiteral("✓")
                                 : state == QLatin1String("failed")  ? QStringLiteral("✗")
                                 : state == QLatin1String("running") ? QStringLiteral("▶")
                                                                     : QStringLiteral("·");
            const QString number = QString::number(step.value(QStringLiteral("index")).toInt() + 1);
            QString line = QStringLiteral("  %1 %2. %3").arg(mark, number, str(step, "text"));
            if (!str(step, "error").isEmpty())
                line += QStringLiteral(": ") + str(step, "error");
            out << line;
        }
    }
    out << QString() << QStringLiteral("Журнал:");
    if (lines.isEmpty())
        out << QStringLiteral("  пуст");
    static const QRegularExpression ownTime(QStringLiteral("^\\d\\d:\\d\\d:\\d\\d "));
    for (const QJsonValue &value : lines) {
        const QJsonObject line = value.toObject();
        const QString text = str(line, "text");
        if (ownTime.match(text).hasMatch())
            out << text;
        else
            out << QDateTime::fromSecsSinceEpoch(qint64(line.value(QStringLiteral("at")).toDouble()))
                           .toString(QStringLiteral("HH:mm:ss "))
                       + text;
    }
    return out.join(QLatin1Char('\n'));
}

QString stateText(const QJsonObject &agent, const QJsonObject &job)
{
    // Ход задания у сеанса свежее записи ядра (её Recovery обновляет раз в несколько секунд).
    QJsonObject current = job;
    const QJsonObject live = agent.value(QStringLiteral("job")).toObject();
    if (!live.isEmpty() && (current.isEmpty() || str(live, "id") == str(current, "id"))) {
        for (auto it = live.begin(); it != live.end(); ++it)
            current.insert(it.key(), it.value());
    }
    const QString jobState = str(current, "state");
    QStringList parts;
    if (!agent.isEmpty()) {
        const QString state = str(agent, "state");
        if (str(agent, "method") != QLatin1String("recovery")) {
            parts << (state == QLatin1String("ready") ? QStringLiteral("Режим обслуживания: хост работает из памяти")
                      : state == QLatin1String("leaving") ? QStringLiteral("Режим обслуживания: возврат в систему")
                                                          : QStringLiteral("Режим обслуживания: переход"));
            return parts.join(QString());
        }
        QString head = QStringLiteral("DNO Recovery");
        const QString boot = bootText(str(agent, "boot"));
        if (state == QLatin1String("waiting"))
            parts << QStringLiteral("нет связи, Recovery подключится сам");
        else if (state == QLatin1String("leaving"))
            parts << (str(agent, "leaving") == QLatin1String("poweroff") ? QStringLiteral("выключается")
                                                                          : QStringLiteral("возврат в систему"));
        else if (state != QLatin1String("ready"))
            parts << (str(agent, "phase").isEmpty() ? QStringLiteral("переход в Recovery") : str(agent, "phase"));
        else {
            if (!boot.isEmpty())
                parts << boot;
            const QString activity = activityText(str(agent, "activity"), str(agent, "leaving"));
            if (!activity.isEmpty() && !(jobActive(jobState) && str(agent, "activity") == QLatin1String("job")))
                parts << activity;
        }
        if (!jobState.isEmpty() && (jobActive(jobState) || jobProblem(jobState))) {
            QString line = QStringLiteral("задание %1").arg(jobStateText(jobState));
            const QString progress = jobProgressText(current);
            if (jobActive(jobState) && !progress.isEmpty())
                line += QStringLiteral(", ") + progress;
            if (jobProblem(jobState) && !str(current, "error").isEmpty())
                line += QStringLiteral(": ") + str(current, "error");
            parts << line;
        }
        return head + (parts.isEmpty() ? QString() : QStringLiteral(": ") + parts.join(QStringLiteral(", ")));
    }
    if (jobState.isEmpty())
        return {};
    QString line = QStringLiteral("Задание DNO Recovery: %1").arg(jobStateText(jobState));
    const QString progress = jobProgressText(current);
    if (jobActive(jobState) && !progress.isEmpty())
        line += QStringLiteral(", ") + progress;
    const double finished = current.value(QStringLiteral("finished")).toDouble();
    if (!jobActive(jobState) && finished > 0)
        line += QStringLiteral(" (%1)").arg(QDateTime::fromSecsSinceEpoch(qint64(finished))
                                                 .toString(QStringLiteral("dd.MM HH:mm")));
    if (jobProblem(jobState) && !str(current, "error").isEmpty())
        line += QStringLiteral(": ") + str(current, "error");
    return line;
}

Mark mark(const QJsonObject &agent, const QJsonObject &job)
{
    const QString live = agent.value(QStringLiteral("job")).toObject().value(QStringLiteral("state")).toString();
    const QString state = str(job, "state");
    if (jobProblem(live) || (jobProblem(state) && !job.value(QStringLiteral("acknowledged")).toBool()))
        return Mark::Problem;
    if (!agent.isEmpty() || jobActive(state))
        return Mark::Active;
    return Mark::None;
}

} // namespace dno::recoverystate
