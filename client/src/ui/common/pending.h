#pragma once

#include <QAction>
#include <QString>
#include <QWidget>

namespace dno {

// Действие ещё не перенесено: видно на своём месте, неактивно, подсказка с этапом
// (docs/TZ.md п. 4.3).
inline QString pendingText(const char *stage)
{
    return QStringLiteral("Переносится на этапе %1").arg(QLatin1String(stage));
}

inline void markPending(QAction *action, const char *stage)
{
    action->setEnabled(false);
    const QString tip = action->toolTip();
    const QString note = pendingText(stage);
    action->setToolTip(tip.isEmpty() || tip == action->text() ? QStringLiteral("%1\n%2").arg(action->text(), note)
                                                              : QStringLiteral("%1\n%2").arg(tip, note));
    action->setProperty("dnoPendingStage", QLatin1String(stage));
}

inline void markPending(QWidget *widget, const char *stage)
{
    widget->setEnabled(false);
    const QString tip = widget->toolTip();
    widget->setToolTip(tip.isEmpty() ? pendingText(stage) : tip + QLatin1Char('\n') + pendingText(stage));
}

} // namespace dno
