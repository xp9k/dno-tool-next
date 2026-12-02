#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QString>
#include <QStringList>

namespace dno {

// Предупреждения ответа импорта ядра (поле warnings: пропущенные поля и записи) строками
// для окна итога; пусто - предупреждений нет. Длинный список сокращается.
inline QString importWarningsText(const QJsonObject &reply, int limit = 20)
{
    const QJsonArray warnings = reply.value(QStringLiteral("warnings")).toArray();
    if (warnings.isEmpty())
        return {};
    QStringList lines;
    for (qsizetype index = 0; index < warnings.size() && index < limit; ++index)
        lines << QStringLiteral("- ") + warnings.at(index).toString();
    if (warnings.size() > limit)
        lines << QStringLiteral("... и ещё %1").arg(warnings.size() - limit);
    return QStringLiteral("Предупреждения:\n") + lines.join(QLatin1Char('\n'));
}

// Текст итога с предупреждениями после пустой строки.
inline QString withImportWarnings(const QString &message, const QJsonObject &reply)
{
    const QString warnings = importWarningsText(reply);
    if (warnings.isEmpty())
        return message;
    return message.isEmpty() ? warnings : message + QStringLiteral("\n\n") + warnings;
}

} // namespace dno
