#pragma once

#include <QProcess>
#include <QProcessEnvironment>
#include <QString>
#include <QStringList>
#include <QUrl>

#include <optional>

namespace dno {

// Пользователь рабочего сеанса, когда программа запущена от root поверх его сеанса (Linux: pkexec,
// sudo). Всё, что программа создаёт вне системных данных, принадлежит ему, а не root.
struct SessionUser
{
    unsigned uid = 0;
    unsigned gid = 0;
    QString name;
    QString home;
};

namespace sessionuser {

// Пользователь сеанса при euid 0 (PKEXEC_UID, SUDO_UID, владелец XDG_RUNTIME_DIR); иначе nullopt.
// Вне Linux всегда nullopt.
std::optional<SessionUser> elevated();

// uid пользователя, у которого запущен клиент (для заголовка X-Client-Uid); 0 - неизвестен или root.
unsigned clientUid();

// Файловые операции GUI-потока (создание файлов, каталогов, QSettings, диалоги) идут от имени
// пользователя сеанса: fsuid, fsgid и группы потока, HOME - его каталог. Процесс остаётся root. Без
// повышения ничего не делает.
// Вызывать в начале main, до первого создания файла.
void adoptForThread();

// Временно вернуть потоку права root для чтения системных данных (каталог данных ядра 0700 root).
class RootFsScope
{
public:
    RootFsScope();
    ~RootFsScope();
    RootFsScope(const RootFsScope &) = delete;
    RootFsScope &operator=(const RootFsScope &) = delete;

private:
    bool m_active = false;
    unsigned m_uid = 0;
    unsigned m_gid = 0;
};

// Окружение для процесса пользователя: HOME, USER, LOGNAME, без PKEXEC_UID и SUDO_*.
QProcessEnvironment userEnvironment(const SessionUser &user, QProcessEnvironment env);

// Процесс стартует от пользователя сеанса (setgroups, setgid, setuid между fork и exec) и с его
// окружением. Без повышения ничего не меняет. Возвращает false, если пользователь не определён
// при euid 0 (тогда запускать от root небезопасно решает вызывающий).
bool runAsUser(QProcess &process);

// Запуск внешней программы без ожидания от пользователя сеанса (при euid 0 - с его uid и окружением).
bool startDetached(const QString &program, const QStringList &arguments);

// Открыть ссылку или каталог в программе пользователя: от root через xdg-open от его имени,
// иначе QDesktopServices.
bool openUrl(const QUrl &url);

} // namespace sessionuser
} // namespace dno
