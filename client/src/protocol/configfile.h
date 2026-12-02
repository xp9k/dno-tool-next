#pragma once

#include <QJsonValue>
#include <QSettings>
#include <QString>

namespace dno::configfile {

// Файл config.conf (INI): раздел на раздел настроек ядра, значения - литерал JSON или просто строка
// (формат и правила записи - core/storage/configfile.py). Клиент читает оттуда тему и подписи до
// подключения к ядру и пишет раздел [storage]; остальные разделы пишет ядро.

// Значение ключа раздела; Undefined, если файла, раздела или ключа нет. Значения верхнего уровня
// (theme, expand, ...) - раздел General.
QJsonValue value(const QString &path, const QString &section, const QString &key);

// Записать строку `ключ=значение` в раздел, остальное в файле не трогается (атомарная замена).
bool setValue(const QString &path, const QString &section, const QString &key, const QString &text,
              QString *error = nullptr);

// QSettings::Format состояния клиента (вид окон, ViewState и др.) в том же config.conf: группы QSettings
// лежат в разделах [ui.<группа>] (ключи без группы - в [ui]). Формат читает и переписывает только их:
// разделы ядра, [storage], комментарии и порядок остальных строк файл сохраняет как есть. Скаляры пишутся
// читаемо (число, true/false, строка), остальные значения (словари, QByteArray и др.) - `@Variant(base64)`.
QSettings::Format settingsFormat();

} // namespace dno::configfile
