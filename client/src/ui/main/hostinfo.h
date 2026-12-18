#pragma once

// Сведения о хостах (пользователь, имя компьютера, время работы...): собирает ядро
// (`/hosts-info`, событие `host_info.updated`), окно хранит последний снимок и строит
// из него подписи списка, подсказку хоста и строку пользователя окна VNC. Там же записи
// трансляций на этот компьютер (`/recording/local`, событие `recording.local`): по ним
// и по полю recording сведений список ставит хосту красный значок записи. И состояние DNO Recovery:
// сеансы хостов (`/partitions/agents`, событие `partitions.agent`) и последнее задание хоста
// (`/partitions/jobs?active=1`, событие `partitions.job`): отметка перед подписью и строка подсказки.

#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QObject>
#include <QSet>
#include <QStringList>

namespace dno {

class CoreConnection;

namespace hostinfo {
// Подпись: пользователь не вошёл и данные ещё запрашиваются.
inline const char *NoUserText = "нет входа";
inline const char *PendingText = "…";
// Отметка перед подписью хоста, который транслирует или записывается.
inline const char *RecordingMark = "● ";
// Отметка хоста в DNO Recovery или с заданием Recovery (ромб; неудачное задание - цветом предупреждения).
inline const char *RecoveryMark = "◆ ";
// Что идёт на хосте: трансляция (отметка цветом текста) или запись (красная отметка).
enum class Recording { None, Stream, Record };
// Поля подсказки по умолчанию (статические и живые).
QStringList defaultTooltipFields();
// Поля подписи из сведений (только при «Запрашивать сведения при пинге»).
bool isCollectedCaptionField(const QString &key);
// Пользователь для подписи: mode login, full или both («логин (полное имя)»).
QString userCaption(bool online, const QJsonObject &info, bool fetching, const QString &mode);
QString hostnameCaption(bool online, const QJsonObject &info, bool fetching);
// Удалённая запись или трансляция на хосте (поле recording сведений, хост в сети); идут обе - запись.
Recording remoteRecording(bool online, const QJsonObject &info);
// Подпись: текстовые поля в порядке fields через « - », пустые части пропускаются.
QString captionText(const QJsonObject &host, const QStringList &fields, bool online, const QJsonObject &info,
                    bool fetching, const QString &mode);
// Подсказка: статические поля, затем живые из сведений (при showLive и хосте в сети);
// local - запись трансляции хоста на этот компьютер (элемент `/recording/local`).
QString tooltipText(const QJsonObject &host, const QStringList &enabled, int sshPort, bool showLive, bool online,
                    const QJsonObject &info, bool fetching, const QJsonObject &local = {});
} // namespace hostinfo

class HostInfoStore : public QObject
{
    Q_OBJECT

public:
    explicit HostInfoStore(CoreConnection *connection, QObject *parent = nullptr);

    // Снимок кэша ядра (при подключении и после переподключения).
    void reload();
    void handleEvent(const QJsonObject &data);
    QJsonObject info(const QString &iid) const { return m_info.value(iid); }
    bool fetching(const QString &iid) const { return m_fetching.contains(iid); }
    // Записи трансляций на этот компьютер: снимок `items` события `recording.local`.
    void setLocalRecordings(const QJsonArray &items);
    // Идущая запись трансляции хоста (пусто - нет).
    QJsonObject localRecording(const QString &iid) const { return m_local.value(iid); }
    // DNO Recovery: сеансы хостов и последнее задание хоста (идущее или итог без отметки «просмотрено»).
    void setRecoveryAgents(const QJsonArray &items);
    void applyRecoveryAgent(const QJsonObject &data);
    void setRecoveryJobs(const QJsonArray &items);
    void applyRecoveryJob(const QJsonObject &job);
    QJsonObject recoveryAgent(const QString &iid) const { return m_agents.value(iid); }
    QJsonObject recoveryJob(const QString &iid) const { return m_jobs.value(iid); }
    // Запрос без проверки статуса хоста (окно VNC).
    void request(const QString &iid, bool force);

signals:
    // Сведения хоста изменились (пустой iid - весь снимок).
    void updated(const QString &iid);

private:
    CoreConnection *m_connection;
    QHash<QString, QJsonObject> m_info;
    QSet<QString> m_fetching;
    QHash<QString, QJsonObject> m_local;
    QHash<QString, QJsonObject> m_agents;
    QHash<QString, QJsonObject> m_jobs;
};

} // namespace dno
