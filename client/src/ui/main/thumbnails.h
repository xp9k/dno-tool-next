#pragma once

#include <QPixmap>
#include <QString>

namespace dno::thumbs {

// Плитка миниатюры размером target: plain - картинка 16:9 по центру прозрачного квадрата;
// иначе кадр в отверстии экрана рамки темы иконок (подложка, кадр, оверлей).
QPixmap compose(const QPixmap &frame, int targetWidth, int targetHeight, bool plain);
// Сбросить кэш оверлея и подложки рамки (смена темы иконок).
void resetCache();
// Текст ошибки источника для подсказки плитки («Миниатюры VNC: источник недоступен»).
QString errorText(const QString &backend, const QString &status);

} // namespace dno::thumbs
