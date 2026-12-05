#include "core/corelauncher.h"

#include "protocol/paths.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QProcess>
#include <QProcessEnvironment>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace dno {

namespace {

QString devProjectRoot()
{
#ifdef DNO_DEV_PROJECT_ROOT
    return QStringLiteral(DNO_DEV_PROJECT_ROOT);
#else
    return {};
#endif
}

QString devPython(const QString &root)
{
#ifdef Q_OS_WIN
    return root + QStringLiteral("/.venv/Scripts/python.exe");
#else
    return root + QStringLiteral("/.venv/bin/python");
#endif
}

QString bundledCore()
{
#ifdef Q_OS_WIN
    const QString name = QStringLiteral("dno-core.exe");
#else
    const QString name = QStringLiteral("dno-core");
#endif
    return QCoreApplication::applicationDirPath() + QLatin1Char('/') + name;
}

} // namespace

CoreLauncher::CoreLauncher(QString base) : m_base(std::move(base))
{
}

bool CoreLauncher::isSystem() const
{
    return QDir::cleanPath(m_base) == QDir::cleanPath(paths::systemDir());
}

QStringList CoreLauncher::arguments() const
{
    // Место хранения задаёт клиент: системный каталог - его папки программы (у ядра из
    // исходников своя папка программы, поэтому путь передаётся явно, см. spawn).
    return {QStringLiteral("--owner-pid"), QString::number(QCoreApplication::applicationPid()),
            QStringLiteral("--storage"), isSystem() ? QStringLiteral("system") : QStringLiteral("user")};
}

QStringList CoreLauncher::command() const
{
    const QString custom = qEnvironmentVariable("DNO_CORE_COMMAND").trimmed();
    if (!custom.isEmpty())
        return {custom};
    const QString bundled = bundledCore();
    if (QFileInfo(bundled).isExecutable())
        return {bundled};
    const QString root = devProjectRoot();
    if (!root.isEmpty() && QFileInfo::exists(devPython(root)))
        return {devPython(root), QStringLiteral("-m"), QStringLiteral("core")};
    return {};
}

QString CoreLauncher::workingDirectory() const
{
    const QString root = devProjectRoot();
    if (!root.isEmpty() && QFileInfo::exists(root + QStringLiteral("/core/__main__.py")))
        return root;
    return QCoreApplication::applicationDirPath();
}

bool CoreLauncher::spawn(QString *error) const
{
    QStringList cmd = command();
    if (cmd.isEmpty()) {
        if (error)
            *error = QStringLiteral("не найден исполняемый файл ядра");
        return false;
    }
    QProcess process;
    process.setProgram(cmd.takeFirst());
    const bool system = isSystem();
    process.setArguments(cmd << arguments());
    process.setWorkingDirectory(workingDirectory());
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    // Переносной сборке DNO_HOME не передаётся: ядро той же сборки знает её папку само, а DNO_HOME
    // для него - профиль пользователя (там же ищется каталог dno-tool для миграции). Заданный в окружении
    // программы DNO_HOME (тесты, отдельный профиль) уходит ядру как есть.
    if (!paths::isPortable())
        env.insert(QStringLiteral("DNO_HOME"), QDir::toNativeSeparators(system ? paths::userDir() : m_base));
    env.insert(QStringLiteral("DNO_SYSTEM_HOME"), QDir::toNativeSeparators(paths::systemDir()));
    process.setProcessEnvironment(env);
    process.setStandardInputFile(QProcess::nullDevice());
    process.setStandardOutputFile(QProcess::nullDevice());
    process.setStandardErrorFile(QProcess::nullDevice());
#ifdef Q_OS_WIN
    // Без консольного окна и вне группы Ctrl+C клиента.
    process.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *args) {
        args->flags &= ~static_cast<DWORD>(CREATE_NEW_CONSOLE);
        args->flags |= CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP;
    });
#endif
    qint64 pid = 0;
    if (!process.startDetached(&pid)) {
        if (error)
            *error = QStringLiteral("не удалось запустить %1: %2")
                         .arg(process.program(), process.errorString());
        return false;
    }
    return true;
}

} // namespace dno
