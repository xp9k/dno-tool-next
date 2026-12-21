#pragma once

// Состояние хоста в DNO Recovery одной строкой: сеанс Recovery или режима обслуживания (событие
// partitions.agent, GET /partitions/agents) и последнее задание хоста (событие partitions.job,
// GET /partitions/jobs?active=1). Общие тексты для подписи и подсказки хоста главного окна, плашки
// редактора разделов и восстановления через Recovery.

#include <QJsonArray>
#include <QJsonObject>
#include <QString>

namespace dno::recoverystate {

// Отметка хоста: нет, хост в Recovery или задание идёт (Active), задание не удалось (Problem).
enum class Mark { None, Active, Problem };

// Вид загрузки Recovery: manual, operator, job.
QString bootText(const QString &boot);
// Что делает Recovery: занятие консоли (activity) или уход (leaving: reboot, poweroff, iso).
QString activityText(const QString &activity, const QString &leaving = {});
// Состояние задания (запись ядра или ход в Recovery).
QString jobStateText(const QString &state);
bool jobActive(const QString &state);
bool jobProblem(const QString &state);
// Ход задания: «шаг N из M: текст» (step с нуля; -1 - шаг не начат).
QString jobProgressText(const QJsonObject &job);
// Текст окна журналов для задания: заголовок (создано, автор, состояние и ошибка), шаги с отметками и ошибками,
// затем строки журнала (lines - ответ GET /partitions/jobs/{id}/log); строка со своим временем Recovery
// выводится как есть, иначе перед ней время записи на сервере.
QString jobLogText(const QJsonObject &job, const QJsonArray &lines);
// Строка состояния для подсказки хоста и плашки; пусто - хост не в Recovery и заданий нет.
QString stateText(const QJsonObject &agent, const QJsonObject &job);
Mark mark(const QJsonObject &agent, const QJsonObject &job);

} // namespace dno::recoverystate
