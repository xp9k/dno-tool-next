#pragma once

// «Открыть в терминале»: системный терминал с ssh к хосту. Команду ssh даёт ядро
// (GET /hosts/{iid}/terminal), окно терминала запускает клиент.

#include <QJsonObject>
#include <QString>
#include <QStringList>

namespace dno {

// Командная строка Windows из аргументов по правилам разбора MSVCRT
// (кавычки вокруг аргументов с пробелами, обратная косая черта перед кавычкой).
QString windowsCommandLine(const QStringList &args);

// Программа и аргументы запуска терминала: Windows Terminal (wt), иначе cmd через
// start; в Linux - первый найденный эмулятор из списка. Пустая программа - терминала нет.
struct TerminalLaunch {
    QString program;
    QStringList arguments;
};
TerminalLaunch terminalLaunch(const QJsonObject &command);

// Запустить терминал; false и текст ошибки, если не удалось.
bool launchSshTerminal(const QJsonObject &command, QString *error);

} // namespace dno
