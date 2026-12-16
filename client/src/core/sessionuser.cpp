#include "core/sessionuser.h"

#include <QByteArray>
#include <QDesktopServices>

#ifdef Q_OS_LINUX
#include <grp.h>
#include <pwd.h>
#include <sys/fsuid.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <vector>
#endif

namespace dno::sessionuser {

#ifdef Q_OS_LINUX

namespace {

// Данные потока, ради которых действует fsuid: после adoptForThread сюда пишутся uid и gid пользователя.
thread_local std::optional<SessionUser> t_adopted;

std::vector<gid_t> groupsOf(const SessionUser &user)
{
    int count = 64;
    std::vector<gid_t> groups(static_cast<size_t>(count));
    const QByteArray name = user.name.toLocal8Bit();
    while (::getgrouplist(name.constData(), static_cast<gid_t>(user.gid), groups.data(), &count) < 0) {
        groups.resize(static_cast<size_t>(count));
    }
    groups.resize(static_cast<size_t>(count));
    return groups;
}

// Смена групп только для вызывающего потока: обёртка glibc setgroups рассылает её всем потокам.
bool setThreadGroups(const std::vector<gid_t> &groups)
{
    return ::syscall(SYS_setgroups, groups.size(), groups.data()) == 0;
}

} // namespace

std::optional<SessionUser> elevated()
{
    if (::geteuid() != 0)
        return std::nullopt;
    uid_t uid = 0;
    for (const char *key : {"PKEXEC_UID", "SUDO_UID"}) {
        bool ok = false;
        const uint value = qEnvironmentVariable(key).toUInt(&ok);
        if (ok && value != 0) {
            uid = value;
            break;
        }
    }
    if (uid == 0) {
        // Каталог времени выполнения сеанса принадлежит его пользователю.
        const QByteArray runtime = qgetenv("XDG_RUNTIME_DIR");
        struct stat info {};
        if (!runtime.isEmpty() && ::stat(runtime.constData(), &info) == 0)
            uid = info.st_uid;
    }
    if (uid == 0)
        return std::nullopt;
    const passwd *entry = ::getpwuid(uid);
    if (!entry)
        return std::nullopt;
    return SessionUser{uid, entry->pw_gid, QString::fromLocal8Bit(entry->pw_name),
                       QString::fromLocal8Bit(entry->pw_dir)};
}

unsigned clientUid()
{
    if (::geteuid() != 0)
        return ::getuid();
    const std::optional<SessionUser> user = elevated();
    return user ? user->uid : 0;
}

void adoptForThread()
{
    const std::optional<SessionUser> user = elevated();
    if (!user || t_adopted)
        return;
    // Порядок: группы и gid, затем uid (после смены fsuid права на смену групп уже не нужны).
    setThreadGroups(groupsOf(*user));
    ::setfsgid(user->gid);
    ::setfsuid(user->uid);
    if (static_cast<unsigned>(::setfsuid(static_cast<uid_t>(-1))) == user->uid) {
        t_adopted = user;
        // sudo и pkexec без окружения сеанса оставляют HOME=/root: ключи SSH, профиль и диалоги
        // файлов искались бы в каталоге root, который пользователю не читается.
        qputenv("HOME", user->home.toLocal8Bit());
    } else {
        ::setfsgid(0);
    }
}

RootFsScope::RootFsScope()
{
    if (!t_adopted)
        return;
    m_uid = t_adopted->uid;
    m_gid = t_adopted->gid;
    ::setfsuid(0);
    ::setfsgid(0);
    m_active = true;
}

RootFsScope::~RootFsScope()
{
    if (!m_active)
        return;
    ::setfsgid(m_gid);
    ::setfsuid(m_uid);
}

QProcessEnvironment userEnvironment(const SessionUser &user, QProcessEnvironment env)
{
    env.insert(QStringLiteral("HOME"), user.home);
    env.insert(QStringLiteral("USER"), user.name);
    env.insert(QStringLiteral("LOGNAME"), user.name);
    for (const char *key : {"PKEXEC_UID", "SUDO_UID", "SUDO_GID", "SUDO_USER", "SUDO_COMMAND"})
        env.remove(QString::fromLatin1(key));
    return env;
}

bool runAsUser(QProcess &process)
{
    if (::geteuid() != 0)
        return true;
    const std::optional<SessionUser> user = elevated();
    if (!user)
        return false;
    process.setProcessEnvironment(userEnvironment(*user, process.processEnvironment().isEmpty()
                                                             ? QProcessEnvironment::systemEnvironment()
                                                             : process.processEnvironment()));
    const std::vector<gid_t> groups = groupsOf(*user);
    const uid_t uid = user->uid;
    const gid_t gid = user->gid;
    // Только вызовы, допустимые между fork и exec.
    process.setChildProcessModifier([groups, uid, gid] {
        if (::setgroups(groups.size(), groups.data()) != 0 || ::setgid(gid) != 0 || ::setuid(uid) != 0)
            ::_exit(126);
    });
    return true;
}

#else

std::optional<SessionUser> elevated() { return std::nullopt; }
unsigned clientUid() { return 0; }
void adoptForThread() {}
RootFsScope::RootFsScope() {}
RootFsScope::~RootFsScope() {}
QProcessEnvironment userEnvironment(const SessionUser &, QProcessEnvironment env) { return env; }
bool runAsUser(QProcess &) { return true; }

#endif

bool startDetached(const QString &program, const QStringList &arguments)
{
    QProcess process;
    process.setProgram(program);
    process.setArguments(arguments);
    // Не определён пользователь сеанса при euid 0: запуск как раньше (от текущего процесса).
    runAsUser(process);
    return process.startDetached();
}

bool openUrl(const QUrl &url)
{
    if (!elevated())
        return QDesktopServices::openUrl(url);
    return startDetached(QStringLiteral("xdg-open"), {url.toString(QUrl::FullyEncoded)});
}

} // namespace dno::sessionuser
