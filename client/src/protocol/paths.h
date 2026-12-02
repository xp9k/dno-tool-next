#pragma once

#include <QString>

// Пути данных; повторяют protocol/paths.py. Пользовательский каталог ~/.dno-tool (DNO_HOME), системный
// (DNO_SYSTEM_HOME) - в Windows %ProgramData%/dno-tool, в Linux <папка программы>/data. Переносная сборка
// Windows (опция CMake DNO_PORTABLE) выбора не имеет: оба каталога - <папка программы>/data (portableDir).
// В каждом: база data.db и служебные файлы ядра в core/.
namespace dno::paths {

// Папка данных переносной сборки (<папка программы>/data); у остальных сборок пусто.
QString portableDir();
bool isPortable();

// DNO_HOME, папка переносной сборки или ~/.dno-tool.
QString userDir();
// Прежнее имя userDir().
QString dataDir();
// DNO_SYSTEM_HOME, папка переносной сборки, в Windows %ProgramData%/dno-tool, иначе <папка программы>/data.
QString systemDir();
// Служебные файлы ядра каталога данных.
QString coreDir(const QString &base);
QString runDir(const QString &base);
QString databaseFile(const QString &base);
QString discoveryFile(const QString &base);
QString tokenFile(const QString &base);
// Параметры config.conf (INI) каталога данных; в пользовательском каталоге ещё раздел [storage] с выбором
// места хранения. Состояние окон клиента (ViewState) - в нём же, разделы [ui.*].
QString configFile(const QString &base);
QString userConfigFile();
// Ключи SSH пользователя: DNO_SSH_DIR или ~/.ssh.
QString userSshDir();
// Тема, иконки и подписи последнего сеанса: применяются до подключения к ядру.
// QLockFile dno-tool: общий для dno-tool и клиента dno-tool.
QString dnoToolLockFile(const QString &base);

} // namespace dno::paths
