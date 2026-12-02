#include "ui/commands/commandtask.h"

#include <QJsonArray>

#include <cmath>

namespace dno {

namespace {

QString valueText(const QJsonValue &value)
{
    if (value.isString())
        return value.toString();
    if (value.isDouble()) {
        const double number = value.toDouble();
        return number == std::floor(number) ? QString::number(qint64(number)) : QString::number(number);
    }
    if (value.isBool())
        return value.toBool() ? QStringLiteral("True") : QStringLiteral("False");
    if (value.isNull())
        return QStringLiteral("None");
    return QStringLiteral("?");
}

QString stepError(const QJsonValue &step)
{
    if (step.isString())
        return {};
    if (!step.isObject())
        return QStringLiteral("шаг должен быть объектом с полями type и text");
    const QJsonObject object = step.toObject();
    const QJsonValue type = object.value(QStringLiteral("type"));
    const QString typeText = type.isUndefined() ? QStringLiteral("ssh") : valueText(type);
    const bool known = type.isUndefined() || (type.isString() && (typeText == QLatin1String("ssh") ||
                                                                  typeText == QLatin1String("sftp") ||
                                                                  typeText == QLatin1String("local")));
    if (!known)
        return QStringLiteral("неизвестный тип шага «%1», допустимы: ssh, sftp, local").arg(typeText);
    const QJsonValue text = object.value(QStringLiteral("text"));
    if (!text.isUndefined() && !text.isString())
        return QStringLiteral("текст шага должен быть строкой");
    const bool ssh = typeText == QLatin1String("ssh");
    const QJsonValue background = object.value(QStringLiteral("background"));
    if (!background.isUndefined()) {
        if (!background.isBool())
            return QStringLiteral("Поле background должно быть boolean");
        if (background.toBool() && !ssh)
            return QStringLiteral("Фоновый запуск доступен только для SSH-шагов");
    }
    const QJsonValue desktop = object.value(QStringLiteral("desktop_session"));
    if (!desktop.isUndefined()) {
        if (!desktop.isBool())
            return QStringLiteral("Поле desktop_session шага должно быть boolean");
        if (desktop.toBool() && !ssh)
            return QStringLiteral("Окружение рабочего стола доступно только для SSH-шагов");
    }
    return {};
}

} // namespace

QString taskError(const QJsonObject &task)
{
    const QJsonValue name = task.value(QStringLiteral("name"));
    if (!name.isString() || name.toString().trimmed().isEmpty())
        return QStringLiteral("у задачи нет имени");
    const QJsonValue commands = task.value(QStringLiteral("commands"));
    if (!commands.isArray())
        return QStringLiteral("поле commands должно быть списком");
    const QJsonValue desktop = task.value(QStringLiteral("desktop_session"));
    if (!desktop.isUndefined() && !desktop.isBool())
        return QStringLiteral("Поле desktop_session должно быть boolean");
    const QJsonValue timeout = task.value(QStringLiteral("timeout"));
    if (!timeout.isUndefined() && (!timeout.isDouble() || !std::isfinite(timeout.toDouble()) || timeout.toDouble() < 0))
        return QStringLiteral("таймаут должен быть неотрицательным числом секунд");
    const QJsonValue params = task.value(QStringLiteral("params"));
    if (!params.isUndefined() && !params.isNull()) {
        bool ok = params.isArray();
        if (ok) {
            for (const QJsonValue &param : params.toArray())
                ok = ok && param.isString();
        }
        if (!ok)
            return QStringLiteral("поле params должно быть списком строк");
    }
    for (const char *field : {"description", "iid"}) {
        const QJsonValue value = task.value(QLatin1String(field));
        if (!value.isUndefined() && !value.isNull() && !value.isString())
            return QStringLiteral("поле %1 должно быть строкой").arg(QLatin1String(field));
    }
    const QJsonArray steps = commands.toArray();
    for (int i = 0; i < steps.size(); ++i) {
        const QString error = stepError(steps.at(i));
        if (!error.isEmpty())
            return QStringLiteral("шаг %1: %2").arg(i + 1).arg(error);
    }
    return {};
}

} // namespace dno
