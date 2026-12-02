#pragma once

#include <QJsonObject>
#include <QString>

namespace dno {

// Текст ошибки задачи или пустая строка. Окно проверяет задачу до ввода параметров,
// ядро - ещё раз при запуске.
QString taskError(const QJsonObject &task);

} // namespace dno
