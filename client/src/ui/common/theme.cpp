#include "ui/common/theme.h"

#include "ui/common/assets.h"

#include <QApplication>
#include <QColor>
#include <QFile>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPalette>
#include <QStyle>
#include <QStyleFactory>

namespace dno {

namespace {

QString g_nativeStyle;
QPalette g_nativePalette;
bool g_nativeSaved = false;

QJsonArray manifest()
{
    QFile file(assetPath(QStringLiteral("themes/manifest.json")));
    if (!file.open(QIODevice::ReadOnly))
        return {};
    return QJsonDocument::fromJson(file.readAll()).array();
}

QJsonObject findTheme(const QString &id)
{
    for (const QJsonValue &value : manifest()) {
        const QJsonObject theme = value.toObject();
        if (theme.value(QStringLiteral("id")).toString() == id)
            return theme;
    }
    return {};
}

// Раскладка цветов по ролям (логика qt-themes, MIT).
QPalette paletteFromColors(const QHash<QString, QColor> &c)
{
    QPalette pal;
    const QColor highlighted = c.value(QStringLiteral("primary"));
    const QColor highlightedText =
        highlighted.valueF() > 0.5 ? c.value(QStringLiteral("mantle")) : c.value(QStringLiteral("text"));
    float h, s, v, a;
    c.value(QStringLiteral("text")).getHsvF(&h, &s, &v, &a);
    const QColor brightText = QColor::fromHsvF(h, s, 1 - v, a);
    const bool darkTheme = c.value(QStringLiteral("text")).value() > c.value(QStringLiteral("base")).value();
    auto col = [&c](const char *key) { return c.value(QLatin1String(key)); };
    if (darkTheme) {
        pal.setColor(QPalette::Base, col("mantle"));
        pal.setColor(QPalette::AlternateBase, col("base"));
    } else {
        pal.setColor(QPalette::Base, col("crust"));
        pal.setColor(QPalette::AlternateBase, col("mantle"));
    }
    pal.setColor(QPalette::Window, col("base"));
    pal.setColor(QPalette::WindowText, col("text"));
    pal.setColor(QPalette::PlaceholderText, col("overlay1"));
    pal.setColor(QPalette::Text, col("text"));
    pal.setColor(QPalette::Button, col("base"));
    pal.setColor(QPalette::ButtonText, col("text"));
    pal.setColor(QPalette::BrightText, brightText);
    pal.setColor(QPalette::ToolTipBase, col("mantle"));
    pal.setColor(QPalette::ToolTipText, col("overlay2"));
    pal.setColor(QPalette::Highlight, highlighted);
    pal.setColor(QPalette::HighlightedText, highlightedText);
    pal.setColor(QPalette::Link, col("secondary"));
    pal.setColor(QPalette::LinkVisited, col("secondary"));
    pal.setColor(QPalette::Light, col("crust"));
    pal.setColor(QPalette::Midlight, col("mantle"));
    pal.setColor(QPalette::Mid, col("surface0"));
    pal.setColor(QPalette::Dark, col("surface1"));
    pal.setColor(QPalette::Shadow, col("overlay0"));
    pal.setColor(QPalette::Inactive, QPalette::Highlight, col("surface1"));
    pal.setColor(QPalette::Inactive, QPalette::Link, col("surface1"));
    pal.setColor(QPalette::Inactive, QPalette::LinkVisited, col("surface1"));
    pal.setColor(QPalette::Disabled, QPalette::WindowText, col("overlay1"));
    pal.setColor(QPalette::Disabled, QPalette::Base, col("base"));
    pal.setColor(QPalette::Disabled, QPalette::AlternateBase, col("base"));
    pal.setColor(QPalette::Disabled, QPalette::Text, col("overlay1"));
    pal.setColor(QPalette::Disabled, QPalette::PlaceholderText, col("overlay1"));
    pal.setColor(QPalette::Disabled, QPalette::Button, col("base"));
    pal.setColor(QPalette::Disabled, QPalette::ButtonText, col("overlay1"));
    pal.setColor(QPalette::Disabled, QPalette::BrightText, col("mantle"));
    pal.setColor(QPalette::Disabled, QPalette::Highlight, col("surface2"));
    pal.setColor(QPalette::Disabled, QPalette::HighlightedText, col("surface0"));
    pal.setColor(QPalette::Disabled, QPalette::Link, col("surface0"));
    pal.setColor(QPalette::Disabled, QPalette::LinkVisited, col("surface0"));
    pal.setColor(QPalette::Accent, col("secondary"));
    pal.setColor(QPalette::Inactive, QPalette::Accent, col("surface1"));
    pal.setColor(QPalette::Disabled, QPalette::Accent, col("surface2"));
    return pal;
}

bool readPalette(const QString &paletteFile, QPalette *out)
{
    QFile file(assetPath(QStringLiteral("themes/") + paletteFile));
    if (!file.open(QIODevice::ReadOnly))
        return false;
    const QJsonObject data = QJsonDocument::fromJson(file.readAll()).object();
    QHash<QString, QColor> colors;
    for (auto it = data.begin(); it != data.end(); ++it)
        colors.insert(it.key(), QColor(it.value().toString()));
    static const char *required[] = {"primary", "secondary", "text",     "base",     "mantle",   "crust",
                                     "surface0", "surface1", "surface2", "overlay0", "overlay1", "overlay2"};
    for (const char *key : required) {
        if (!colors.value(QLatin1String(key)).isValid())
            return false;
    }
    *out = paletteFromColors(colors);
    return true;
}

void restoreNative(QApplication &app)
{
    app.setStyleSheet(QString());
    app.setPalette(g_nativePalette);
    if (!g_nativeStyle.isEmpty())
        app.setStyle(QStyleFactory::create(g_nativeStyle));
}

} // namespace

QList<ThemeInfo> listThemes()
{
    QList<ThemeInfo> result;
    for (const QJsonValue &value : manifest()) {
        const QJsonObject theme = value.toObject();
        result.append({theme.value(QStringLiteral("id")).toString(),
                       theme.value(QStringLiteral("name")).toString(),
                       theme.value(QStringLiteral("dark")).toBool()});
    }
    return result;
}

QString applyTheme(QApplication &app, const QString &themeId)
{
    if (!g_nativeSaved) {
        g_nativeStyle = app.style()->name();
        g_nativePalette = app.palette();
        g_nativeSaved = true;
    }
    // Пустой id - битый конфиг: тема по умолчанию, а не системная.
    if (themeId.isEmpty())
        return applyTheme(app, QLatin1String(FallbackThemeId));
    if (themeId == QLatin1String(SystemThemeId)) {
        restoreNative(app);
        return themeId;
    }
    const QJsonObject theme = findTheme(themeId);
    QPalette palette;
    if (theme.isEmpty() || !readPalette(theme.value(QStringLiteral("palette_file")).toString(), &palette)) {
        if (themeId != QLatin1String(FallbackThemeId))
            return applyTheme(app, QLatin1String(FallbackThemeId));
        restoreNative(app);
        return QLatin1String(SystemThemeId);
    }
    app.setStyle(QStyleFactory::create(QStringLiteral("Fusion")));
    app.setPalette(palette);
    app.setStyleSheet(QString());
    return themeId;
}

} // namespace dno
