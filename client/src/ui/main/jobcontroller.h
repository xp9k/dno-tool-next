#pragma once

#include "core/apiresult.h"

#include <QHash>
#include <QJsonObject>
#include <QObject>
#include <QSet>
#include <QStringList>

#include <functional>

namespace dno {

class CoreConnection;

// Задание на хостах в ядре и его события для окон: начало на хосте, живой вывод,
// ожидание ввода, итог хоста, завершение. События ядра job.* приходят через handleEvent.
class JobController : public QObject
{
    Q_OBJECT

public:
    explicit JobController(CoreConnection *connection, QObject *parent = nullptr);

    bool isRunning() const { return m_running; }
    QString jobId() const { return m_jobId; }
    // Хост начал выполнение и итога ещё нет: ввод примет активная SSH-сессия.
    bool isHostActive(const QString &iid) const { return m_started.contains(iid) && !m_reported.contains(iid); }

    // Запуск: задача целиком, хосты, значения параметров. Колбэк - ответ ядра.
    void start(const QJsonObject &task, const QStringList &iids, const QJsonObject &params,
               std::function<void(const ApiResult &)> done);
    void cancel();
    // Ввод в активную сессию хоста; false - сессии нет.
    bool sendInput(const QString &iid, const QString &text);

    void handleEvent(const QJsonObject &event);
    // Переподключение: состояние задания из GET /jobs/current.
    void resync();

signals:
    void deviceStarted(const QString &iid);
    void progress(const QString &iid, const QString &text);
    void inputWaitChanged(const QString &iid, bool waiting);
    void resultReady(const QString &iid, bool success, const QString &output);
    void finished(bool cancelled);

private:
    void deliverResult(const QString &iid, bool success, const QString &output, bool truncated);
    void finishIfDone();
    void markLost();

    CoreConnection *m_connection;
    QString m_jobId;
    bool m_running = false;
    bool m_finishPending = false;
    bool m_cancelled = false;
    int m_fetching = 0;
    QStringList m_hosts;
    QSet<QString> m_started;
    QSet<QString> m_reported;
};

} // namespace dno
