#include "ui/common/hintlabel.h"

#include <QApplication>
#include <QEvent>
#include <QPalette>

namespace dno {

HintLabel::HintLabel(const QString &text, QWidget *parent) : QLabel(text, parent)
{
    setWordWrap(true);
    applyColor();
}

QColor HintLabel::hintColor(const QPalette &palette)
{
    const QColor text = palette.color(QPalette::Active, QPalette::WindowText);
    const QColor window = palette.color(QPalette::Active, QPalette::Window);
    const auto mix = [](int a, int b) { return (a * 3 + b) / 4; };
    return QColor(mix(text.red(), window.red()), mix(text.green(), window.green()), mix(text.blue(), window.blue()));
}

void HintLabel::applyColor()
{
    QPalette own = palette();
    own.setColor(QPalette::All, QPalette::WindowText, hintColor(QApplication::palette()));
    setPalette(own);
}

void HintLabel::changeEvent(QEvent *event)
{
    QLabel::changeEvent(event);
    // Только смена палитры приложения: собственный setPalette этого не вызывает, рекурсии нет.
    if (event->type() == QEvent::ApplicationPaletteChange)
        applyColor();
}

} // namespace dno
