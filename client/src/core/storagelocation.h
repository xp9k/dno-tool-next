#pragma once

#include <QString>

namespace dno {

// Место хранения данных; повторяет core/storage/location.py.
// Системные данные (<папка программы>/data) - только у клиента с правами администратора.
struct StorageLocation {
    QString kind; // "user" или "system"
    QString base;
    // Почему выбор человека не применён (пусто - применён).
    QString reason;
};

// Права администратора (UAC в Windows, euid 0 в Linux); DNO_ASSUME_ADMIN=1 - для тестов.
bool isAdministrator();
// Выбор места хранения из ~/.dno-tool/config.conf ([core] storage): "user", "system" или путь к папке данных.
// Путь к пользовательской или системной папке равен её виду; другая папка пока не поддерживается (reason).
struct StorageChoice {
    QString kind; // "user", "system" или пусто
    QString reason;
};
StorageChoice parseStorageChoice(const QString &value);
// Вид выбранного места хранения или пусто.
QString storageChoice();
bool writeStorageChoice(const QString &kind, QString *error = nullptr);
StorageLocation resolveStorage();
QString storageBase(const QString &kind);

inline const char *notAdminReason()
{
    return "Системные данные доступны только при запуске от имени администратора";
}

} // namespace dno
