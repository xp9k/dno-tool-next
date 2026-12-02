#pragma once

#include <QJsonObject>
#include <QJsonValue>
#include <QString>

namespace dno {

// Итог запроса к API ядра.
struct ApiResult {
    bool ok = false;
    int status = 0;        // HTTP-код, 0 - нет связи
    QJsonValue data;       // тело ответа
    QString code;          // машинный код ошибки (unauthorized, conflict, ...)
    QString message;       // текст ошибки для человека
    QJsonObject extra;     // дополнительные поля ошибки (у conflict - revision)

    QJsonObject object() const { return data.toObject(); }
};

} // namespace dno
