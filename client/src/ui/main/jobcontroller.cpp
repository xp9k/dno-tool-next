#include "ui/main/jobcontroller.h"

#include "core/coreconnection.h"

#include <QJsonArray>
#include <QUuid>

namespace dno {

namespace {

// Итог хоста, когда ядро перезапустилось посреди задания: результат неизвестен.
const QString LostText = QStringLiteral("Потеря связи с ядром: результат выполнения неизвестен");

} // namespace

JobController::JobController(CoreConnection *connection, QObject *parent) : QObject(parent), m_connection(connection)
{
}

void JobController::start(const QJsonObject &task, const QStringList &iids, const QJsonObject &params,
                          std::function<void(const ApiResult &)> done)
{
    // Идентификатор задаёт клиент: события задания могут прийти раньше ответа.
    const QString jobId = QUuid::createUuid().toString(QUuid::Id128);
    m_jobId = jobId;
    m_running = true;
    m_finishPending = false;
    m_cancelled = false;
    m_fetching = 0;
    m_hosts = iids;
    m_started.clear();
    m_reported.clear();
    QJsonObject body{{QStringLiteral("task"), task},
                     {QStringLiteral("hosts"), QJsonArray::fromStringList(iids)},
                     {QStringLiteral("job_id"), jobId}};
    if (!params.isEmpty())
        body.insert(QStringLiteral("params"), params);
    m_connection->request("POST", QStringLiteral("/jobs"), body, {}, this, [this, jobId, done](const ApiResult &result) {
        if (!result.ok && m_jobId == jobId) {
            // Задание не запущено: состояние сбрасывается без сигнала finished.
            m_running = false;
            m_jobId.clear();
        }
        if (done)
            done(result);
    });
}

void JobController::cancel()
{
    if (!m_running || m_jobId.isEmpty())
        return;
    m_cancelled = true;
    m_connection->request("POST", QStringLiteral("/jobs/%1/cancel").arg(m_jobId), QJsonValue(), {}, this,
                          [](const ApiResult &) {});
}

bool JobController::sendInput(const QString &iid, const QString &text)
{
    if (!m_running || !isHostActive(iid))
        return false;
    m_connection->request("POST", QStringLiteral("/jobs/%1/input").arg(m_jobId),
                          QJsonObject{{QStringLiteral("iid"), iid}, {QStringLiteral("text"), text}}, {}, this,
                          [](const ApiResult &) {});
    return true;
}

void JobController::handleEvent(const QJsonObject &event)
{
    const QString type = event.value(QStringLiteral("type")).toString();
    if (!type.startsWith(QLatin1String("job.")))
        return;
    const QJsonObject data = event.value(QStringLiteral("data")).toObject();
    if (m_jobId.isEmpty() || data.value(QStringLiteral("job_id")).toString() != m_jobId)
        return;
    if (type == QLatin1String("job.host")) {
        const QString iid = data.value(QStringLiteral("iid")).toString();
        if (m_reported.contains(iid))
            return;
        const QString state = data.value(QStringLiteral("state")).toString();
        if (!m_started.contains(iid)) {
            m_started.insert(iid);
            emit deviceStarted(iid);
            if (state == QLatin1String("executing"))
                return;
        }
        emit inputWaitChanged(iid, state == QLatin1String("input_wait"));
    } else if (type == QLatin1String("job.output")) {
        const QJsonObject chunks = data.value(QStringLiteral("chunks")).toObject();
        for (auto it = chunks.begin(); it != chunks.end(); ++it) {
            if (m_reported.contains(it.key()))
                continue;
            m_started.insert(it.key());
            emit progress(it.key(), it.value().toString());
        }
    } else if (type == QLatin1String("job.result")) {
        deliverResult(data.value(QStringLiteral("iid")).toString(), data.value(QStringLiteral("success")).toBool(),
                      data.value(QStringLiteral("output")).toString(), data.value(QStringLiteral("truncated")).toBool());
    } else if (type == QLatin1String("job.finished")) {
        m_cancelled = m_cancelled || data.value(QStringLiteral("cancelled")).toBool();
        m_finishPending = true;
        finishIfDone();
    }
}

void JobController::deliverResult(const QString &iid, bool success, const QString &output, bool truncated)
{
    if (iid.isEmpty() || m_reported.contains(iid))
        return;
    m_reported.insert(iid);
    if (!truncated) {
        emit resultReady(iid, success, output);
        return;
    }
    // Длинный итог в событии урезан: полный текст запрашивается отдельно, итог
    // показывается после него (статус определяется по всему тексту).
    ++m_fetching;
    const QString jobId = m_jobId;
    m_connection->get(QStringLiteral("/jobs/%1/output/%2").arg(jobId, iid), this,
                      [this, jobId, iid, success, output](const ApiResult &result) {
                          --m_fetching;
                          if (jobId != m_jobId)
                              return;
                          const QString full =
                              result.ok ? result.object().value(QStringLiteral("output")).toString() : output;
                          emit resultReady(iid, success, full);
                          finishIfDone();
                      });
}

void JobController::finishIfDone()
{
    if (!m_finishPending || m_fetching > 0 || !m_running)
        return;
    m_finishPending = false;
    m_running = false;
    emit finished(m_cancelled);
}

void JobController::markLost()
{
    for (const QString &iid : std::as_const(m_hosts)) {
        if (!m_reported.contains(iid)) {
            m_reported.insert(iid);
            emit resultReady(iid, false, LostText);
        }
    }
    m_finishPending = true;
    finishIfDone();
}

void JobController::resync()
{
    if (!m_running || m_jobId.isEmpty())
        return;
    const QString jobId = m_jobId;
    m_connection->get(QStringLiteral("/jobs/current"), this, [this, jobId](const ApiResult &result) {
        if (jobId != m_jobId || !m_running || !result.ok)
            return;
        const QJsonObject job = result.object().value(QStringLiteral("job")).toObject();
        if (job.value(QStringLiteral("job_id")).toString() != jobId) {
            // Ядро не знает задания (перезапущено): итог неизвестен.
            markLost();
            return;
        }
        for (const QJsonValue &value : job.value(QStringLiteral("hosts")).toArray()) {
            const QJsonObject host = value.toObject();
            const QString iid = host.value(QStringLiteral("iid")).toString();
            const QString state = host.value(QStringLiteral("state")).toString();
            if (state == QLatin1String("done")) {
                if (!m_started.contains(iid)) {
                    m_started.insert(iid);
                    emit deviceStarted(iid);
                }
                deliverResult(iid, host.value(QStringLiteral("success")).toBool(),
                              host.value(QStringLiteral("output")).toString(),
                              host.value(QStringLiteral("truncated")).toBool());
            } else if (state == QLatin1String("executing") || state == QLatin1String("input_wait")) {
                if (!m_started.contains(iid)) {
                    m_started.insert(iid);
                    emit deviceStarted(iid);
                }
                emit inputWaitChanged(iid, state == QLatin1String("input_wait"));
            }
        }
        if (!job.value(QStringLiteral("running")).toBool()) {
            m_cancelled = m_cancelled || job.value(QStringLiteral("cancelled")).toBool();
            m_finishPending = true;
            finishIfDone();
        }
    });
}

} // namespace dno
