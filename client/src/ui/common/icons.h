#pragma once

#include <QByteArray>
#include <QIcon>
#include <QRectF>
#include <QString>
#include <QStringList>

class QAction;
class QAbstractButton;

namespace dno {

// Иконки по ключам.
//
// Ключ -> имя файла: assets/icons/icon_files.json. Файл берётся
// из assets/icons/<тема>.zip, при отсутствии - из flat.zip. SVG рисуется векторно под любой
// размер; у переключателей вариант `<ключ>_on` - состояние QIcon::On.
// Неактивное состояние рисуется серым: так видны ещё не перенесённые действия.
namespace icons {

inline constexpr const char *FallbackTheme = "flat";

void setTheme(const QString &themeId);
QString theme();
QByteArray fileBytes(const QString &fileName);
QByteArray keyBytes(const QString &key);

// Рамка миниатюр темы (theme.json -> thumbnail): viewBox оверлея, отверстие экрана в его
// координатах, файлы оверлея и подложки. У темы без theme.json - встроенный шаблон.
struct ThumbnailLayout {
    QRectF viewBox{12.0, 12.0, 104.0, 106.0};
    QRectF hole{18.0, 26.125, 92.0, 51.75};
    QString overlay = QStringLiteral("thumb_template.svg");
    QString underlay;
};
ThumbnailLayout thumbnailLayout();
QIcon icon(const QString &key);
QIcon toggleIcon(const QString &key);
// Три точки кнопки переполнения тулбара цветом палитры (toolbar_overflow.svg, __COLOR__).
QIcon overflowIcon();

// Иконки пользовательских панелей: спецификация theme:<ключ> | pack:<файл> | color:<файл> |
// file:<путь>; пустая или ненайденная - иконка команды.
QIcon customIcon(const QString &spec);
// Имена файлов пака «mono» или «color» (assets/custom/<пак>.zip), по алфавиту.
QStringList packNames(const QString &pack);
QByteArray packBytes(const QString &pack, const QString &fileName);
// Каталог своих иконок пользователя (~/.dno-tool/custom_icons) и файлы в нём.
QString userIconsDir();
QStringList userIconNames();
// currentColor монохромных SVG - цветом палитры.
QByteArray tintCurrentColor(const QByteArray &data);
QIcon iconFromBytes(const QByteArray &data);
// Все ключи иконок темы, по алфавиту.
QStringList keys();

} // namespace icons
} // namespace dno
