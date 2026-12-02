#pragma once

// Сведения о хостах (пользователь, имя компьютера, время работы...): собирает ядро
// (`/hosts-info`, событие `host_info.updated`), окно хранит последний снимок и строит
// из него подписи списка, подсказку хоста и строку пользователя окна VNC.

#include <QHash>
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
// Отметка хоста, на котором идёт удалённая запись или трансляция.
inline const char *RecordingMark = "● ";
// Поля подсказки по умолчанию (статические и живые).
QStringList defaultTooltipFields();
// Поля подписи из сведений (только при «Запрашивать сведения при пинге»).
bool isCollectedCaptionField(const QString &key);
// Пользователь для подписи: mode login, full или both («логин (полное имя)»).
QString userCaption(bool online, const QJsonObject &info, bool fetching, const QString &mode);
QString hostnameCaption(bool online, const QJsonObject &info, bool fetching);
// Отметка «идёт запись или трансляция» (поле recording сведений): пусто, если нет.
QString recordingMark(bool online, const QJsonObject &info);
// Подпись: текстовые поля в порядке fields через « - », пустые части пропускаются.
QString captionText(const QJsonObject &host, const QStringList &fields, bool online, const QJsonObject &info,
                    bool fetching, const QString &mode);
// Подсказка: статические поля, затем живые из сведений (при showLive и хосте в сети).
QString tooltipText(const QJsonObject &host, const QStringList &enabled, int sshPort, bool showLive, bool online,
                    const QJsonObject &info, bool fetching);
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
    // Запрос без проверки статуса хоста (окно VNC).
    void request(const QString &iid, bool force);

signals:
    // Сведения хоста изменились (пустой iid - весь снимок).
    void updated(const QString &iid);

private:
    CoreConnection *m_connection;
    QHash<QString, QJsonObject> m_info;
    QSet<QString> m_fetching;
};

} // namespace dno
