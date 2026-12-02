#pragma once

#include <QLabel>

namespace dno {

// Пояснение под полями окна: текст темы, смешанный с фоном (читается в любой теме), перенос строк включён.
// Цвет берётся из палитры приложения и пересчитывается при смене темы. Не использовать для подсказок
// palette(mid) и setEnabled(false): в темах это цвет фона и «выключенный» серый, текст почти не виден.
class HintLabel : public QLabel
{
public:
    explicit HintLabel(const QString &text = QString(), QWidget *parent = nullptr);

    // Цвет пояснения для палитры: 75% текста и 25% фона окна.
    static QColor hintColor(const QPalette &palette);

protected:
    void changeEvent(QEvent *event) override;

private:
    void applyColor();
};

} // namespace dno
