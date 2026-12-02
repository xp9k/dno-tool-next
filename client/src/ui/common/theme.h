#pragma once

#include <QList>
#include <QString>

class QApplication;

namespace dno {

// Темы оформления: палитры assets/themes/<id>/theme.json на стиле Fusion.
// Тема "system" - нативные стиль и палитра.
struct ThemeInfo {
    QString id;
    QString name;
    bool dark = false;
};

inline constexpr const char *SystemThemeId = "system";
inline constexpr const char *FallbackThemeId = "github-dark";

QList<ThemeInfo> listThemes();
// Применить тему, вернуть фактически установленный id (с откатом на запасную).
QString applyTheme(QApplication &app, const QString &themeId);

} // namespace dno
