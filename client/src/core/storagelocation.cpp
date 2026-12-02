#include "core/storagelocation.h"

#include "protocol/configfile.h"
#include "protocol/paths.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>
#else
#include <unistd.h>
#endif

namespace dno {

namespace {

// Где лежит выбор места хранения в config.conf пользователя (тот же файл читает и ядро).
const char choiceSection[] = "core";
const char choiceKey[] = "storage";

bool sameDir(const QString &a, const QString &b)
{
#ifdef Q_OS_WIN
    const Qt::CaseSensitivity cs = Qt::CaseInsensitive;
#else
    const Qt::CaseSensitivity cs = Qt::CaseSensitive;
#endif
    return QDir::cleanPath(QFileInfo(a).absoluteFilePath()).compare(QDir::cleanPath(QFileInfo(b).absoluteFilePath()), cs) == 0;
}

} // namespace

bool isAdministrator()
{
    const QString assumed = qEnvironmentVariable("DNO_ASSUME_ADMIN").trimmed();
    if (assumed == QLatin1String("1"))
        return true;
    if (assumed == QLatin1String("0"))
        return false;
#ifdef Q_OS_WIN
    BOOL member = FALSE;
    SID_IDENTIFIER_AUTHORITY authority = SECURITY_NT_AUTHORITY;
    PSID admins = nullptr;
    if (AllocateAndInitializeSid(&authority, 2, SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_ADMINS, 0, 0, 0, 0,
                                 0, 0, &admins)) {
        // Токен процесса: у неповышенного администратора группа отключена (UAC).
        if (!CheckTokenMembership(nullptr, admins, &member))
            member = FALSE;
        FreeSid(admins);
    }
    return member != FALSE;
#else
    return geteuid() == 0;
#endif
}

StorageChoice parseStorageChoice(const QString &value)
{
    const QString text = value.trimmed();
    if (text.isEmpty() || text == QLatin1String("user") || text == QLatin1String("system"))
        return {text, {}};
    if (QDir::isAbsolutePath(text)) {
        if (sameDir(text, paths::systemDir()))
            return {QStringLiteral("system"), {}};
        if (sameDir(text, paths::userDir()))
            return {QStringLiteral("user"), {}};
    }
    return {{}, QStringLiteral("Папка данных «%1» не поддерживается: доступны пользовательские и системные данные").arg(text)};
}

StorageChoice readStorageChoice()
{
    const QJsonValue value = configfile::value(paths::userConfigFile(), QLatin1String(choiceSection), QLatin1String(choiceKey));
    return parseStorageChoice(value.isString() ? value.toString() : QString());
}

QString storageChoice()
{
    return readStorageChoice().kind;
}

bool writeStorageChoice(const QString &kind, QString *error)
{
    return configfile::setValue(paths::userConfigFile(), QLatin1String(choiceSection), QLatin1String(choiceKey), kind, error);
}

QString storageBase(const QString &kind)
{
    if (paths::isPortable())
        return paths::portableDir();
    return kind == QLatin1String("system") ? paths::systemDir() : paths::userDir();
}

StorageLocation resolveStorage()
{
    const QString user = QStringLiteral("user");
    const QString system = QStringLiteral("system");
    // Переносная сборка: одна папка данных рядом с программой, выбора нет.
    if (paths::isPortable())
        return {system, paths::portableDir(), {}};
    const StorageChoice choice = readStorageChoice();
    const QString &selected = choice.kind;
    if (selected == system) {
        if (isAdministrator())
            return {system, paths::systemDir(), {}};
        return {user, paths::userDir(), QString::fromUtf8(notAdminReason())};
    }
    if (selected == user)
        return {user, paths::userDir(), {}};
    // Отдельный профиль (DNO_HOME) без выбора - пользовательские данные.
    if (!qEnvironmentVariable("DNO_HOME").trimmed().isEmpty())
        return {user, paths::userDir(), choice.reason};
    if (isAdministrator())
        return {system, paths::systemDir(), choice.reason};
    return {user, paths::userDir(), choice.reason};
}

} // namespace dno
