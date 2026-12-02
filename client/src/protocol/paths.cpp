#include "protocol/paths.h"

#include <QCoreApplication>
#include <QDir>
#include <QtGlobal>

namespace dno::paths {

namespace {

QString expanded(QString path)
{
    path = path.trimmed();
    if (path.startsWith(QLatin1Char('~')))
        path.replace(0, 1, QDir::homePath());
    return QDir::cleanPath(path);
}

} // namespace

QString portableDir()
{
    // Вариант сборки (опция CMake DNO_PORTABLE), совпадает с ядром той же сборки (protocol/paths.py
    // portable_dir): единственное место, где определяется папка данных переносной сборки.
#if DNO_PORTABLE_BUILD
    return QCoreApplication::applicationDirPath() + QStringLiteral("/data");
#else
    return {};
#endif
}

bool isPortable()
{
    return !portableDir().isEmpty();
}

QString userDir()
{
    const QString override = qEnvironmentVariable("DNO_HOME").trimmed();
    if (!override.isEmpty())
        return expanded(override);
    if (isPortable())
        return portableDir();
    return QDir::homePath() + QStringLiteral("/.dno-tool");
}

QString dataDir()
{
    return userDir();
}

QString systemDir()
{
    const QString override = qEnvironmentVariable("DNO_SYSTEM_HOME").trimmed();
    if (!override.isEmpty())
        return expanded(override);
    if (isPortable())
        return portableDir();
#ifdef Q_OS_WIN
    QString root = qEnvironmentVariable("ProgramData").trimmed();
    if (root.isEmpty())
        root = qEnvironmentVariable("ALLUSERSPROFILE").trimmed();
    if (root.isEmpty())
        root = QStringLiteral("C:/ProgramData");
    return QDir::cleanPath(QDir::fromNativeSeparators(root)) + QStringLiteral("/dno-tool");
#else
    return QCoreApplication::applicationDirPath() + QStringLiteral("/data");
#endif
}

QString coreDir(const QString &base)
{
    return base + QStringLiteral("/core");
}

QString runDir(const QString &base)
{
    return coreDir(base);
}

QString databaseFile(const QString &base)
{
    return base + QStringLiteral("/data.db");
}

QString discoveryFile(const QString &base)
{
    return coreDir(base) + QStringLiteral("/core.json");
}

QString tokenFile(const QString &base)
{
    return coreDir(base) + QStringLiteral("/core.token");
}

QString configFile(const QString &base)
{
    return base + QStringLiteral("/config.conf");
}

QString userConfigFile()
{
    return configFile(userDir());
}

QString userSshDir()
{
    const QString override = qEnvironmentVariable("DNO_SSH_DIR").trimmed();
    if (!override.isEmpty())
        return expanded(override);
    return QDir::homePath() + QStringLiteral("/.ssh");
}

QString dnoToolLockFile(const QString &base)
{
    return base + QStringLiteral("/dno-tool.lock");
}

} // namespace dno::paths
