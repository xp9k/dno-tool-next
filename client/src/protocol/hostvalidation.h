#pragma once

#include <QJsonObject>
#include <QString>
#include <QStringList>

// Проверка полей хоста; те же правила, что protocol/hosts.py (ядро проверяет повторно):
// поля только из hostFieldOrder() со своими типами, null равносилен отсутствию поля.
namespace dno::protocol {

// Поля хоста в порядке хранения (столбцы таблицы hosts ядра).
const QStringList &hostFieldOrder();
// Пустая строка - хост корректен, иначе текст ошибки для человека.
QString validateHost(const QJsonObject &host);
QString validateFolderName(const QString &name);

} // namespace dno::protocol
