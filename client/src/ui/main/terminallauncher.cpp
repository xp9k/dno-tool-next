#include "ui/main/terminallauncher.h"
#include "core/sessionuser.h"

#include <QJsonArray>
#include <QProcess>
#include <QStandardPaths>

#ifdef Q_OS_WIN
#include <windows.h>
#endif

namespace dno {

QString windowsCommandLine(const QStringList &args)
{
    QString result;
    for (const QString &arg : args) {
        if (!result.isEmpty())
            result += QLatin1Char(' ');
        const bool quote = arg.isEmpty() || arg.contains(QLatin1Char(' ')) || arg.contains(QLatin1Char('\t'));
        if (quote)
            result += QLatin1Char('"');
        int backslashes = 0;
        for (const QChar c : arg) {
            if (c == QLatin1Char('\\')) {
                ++backslashes;
            } else if (c == QLatin1Char('"')) {
                // Косые черты перед кавычкой удваиваются, сама кавычка экранируется.
                result += QString(backslashes * 2, QLatin1Char('\\'));
                backslashes = 0;
                result += QStringLiteral("\\\"");
            } else {
                result += QString(backslashes, QLatin1Char('\\'));
                backslashes = 0;
                result += c;
            }
        }
        result += QString(backslashes, QLatin1Char('\\'));
        if (quote) {
            // Косые черты перед закрывающей кавычкой тоже удваиваются.
            result += QString(backslashes, QLatin1Char('\\'));
            result += QLatin1Char('"');
        }
    }
    return result;
}

TerminalLaunch terminalLaunch(const QJsonObject &command)
{
#ifdef Q_OS_WIN
    const QString ssh = command.value(QStringLiteral("command")).toString();
    // Windows Terminal, если он есть, иначе обычная консоль cmd.
    if (!QStandardPaths::findExecutable(QStringLiteral("wt")).isEmpty())
        return {QStringLiteral("wt"), {QStringLiteral("cmd"), QStringLiteral("/k"), ssh}};
    return {QStringLiteral("cmd"), {QStringLiteral("/c"), QStringLiteral("start cmd /k ") + ssh}};
#else
    // Флаг отделяет команду от параметров эмулятора: gnome-terminal и mate-terminal
    // принимают остаток строки только после «--», xfce4-terminal - после «-x»
    // («-e» у них берёт ровно один аргумент), остальные - после «-e».
    static const QList<QPair<QString, QString>> terminals{
        {QStringLiteral("konsole"), QStringLiteral("-e")},
        {QStringLiteral("gnome-terminal"), QStringLiteral("--")},
        {QStringLiteral("x-terminal-emulator"), QStringLiteral("-e")},
        {QStringLiteral("xfce4-terminal"), QStringLiteral("-x")},
        {QStringLiteral("mate-terminal"), QStringLiteral("--")},
        {QStringLiteral("lxterminal"), QStringLiteral("-e")},
        {QStringLiteral("xterm"), QStringLiteral("-e")},
    };
    const QString wrapper = command.value(QStringLiteral("wrapper")).toString();
    for (const auto &[binary, flag] : terminals) {
        if (!QStandardPaths::findExecutable(binary).isEmpty())
            return {binary, {flag, QStringLiteral("bash"), QStringLiteral("-c"), wrapper}};
    }
    return {};
#endif
}

bool launchSshTerminal(const QJsonObject &command, QString *error)
{
    const TerminalLaunch launch = terminalLaunch(command);
    if (launch.program.isEmpty()) {
        if (error)
            *error = QStringLiteral("No supported terminal emulator found.");
        return false;
    }
    QProcess process;
    process.setProgram(launch.program);
#ifdef Q_OS_WIN
    // Строка собирается сама: cmd и wt разбирают её не так, как Qt экранирует аргументы.
    process.setNativeArguments(windowsCommandLine(launch.arguments));
    process.setCreateProcessArgumentsModifier(
        [](QProcess::CreateProcessArguments *args) { args->flags |= CREATE_NEW_CONSOLE; });
#else
    process.setArguments(launch.arguments);
    // Konsole делает chdir до exec: рабочий каталог - домашний каталог пользователя.
    process.setWorkingDirectory(QStandardPaths::writableLocation(QStandardPaths::HomeLocation));
    // Терминал и ssh в нём работают от пользователя сеанса, а не от root (known_hosts, ключи).
    sessionuser::runAsUser(process);
#endif
    qint64 pid = 0;
    if (!process.startDetached(&pid)) {
        if (error)
            *error = process.errorString();
        return false;
    }
    return true;
}

} // namespace dno
