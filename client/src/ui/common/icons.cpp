#include "ui/common/icons.h"

#include "ui/common/assets.h"
#include "protocol/paths.h"

#include <QApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QIconEngine>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMutex>
#include <QPainter>
#include <QPalette>
#include <QPixmap>
#include <QRegularExpression>
#include <QStyle>
#include <QStyleOption>
#include <QSvgRenderer>

#include <memory>

#include <QtCore/private/qzipreader_p.h>

namespace dno::icons {

namespace {

QString g_theme = QLatin1String(FallbackTheme);
QHash<QString, QString> g_files;
QHash<QString, std::shared_ptr<QHash<QString, QByteArray>>> g_zipCache;
QMutex g_mutex;

const QHash<QString, QString> &files()
{
    if (g_files.isEmpty()) {
        QFile file(assetPath(QStringLiteral("icons/icon_files.json")));
        if (file.open(QIODevice::ReadOnly)) {
            const QJsonObject obj = QJsonDocument::fromJson(file.readAll()).object();
            for (auto it = obj.begin(); it != obj.end(); ++it)
                g_files.insert(it.key(), it.value().toString());
        }
    }
    return g_files;
}

// Содержимое zip целиком (иконки маленькие, тем немного): имя файла -> байты.
// Из имени берётся только basename (защита от выхода за пределы).
std::shared_ptr<QHash<QString, QByteArray>> zipFileContents(const QString &relative)
{
    auto it = g_zipCache.constFind(relative);
    if (it != g_zipCache.cend())
        return *it;
    auto contents = std::make_shared<QHash<QString, QByteArray>>();
    QZipReader reader(assetPath(relative));
    if (reader.status() == QZipReader::NoError) {
        const auto entries = reader.fileInfoList();
        for (const QZipReader::FileInfo &info : entries) {
            if (!info.isFile)
                continue;
            const QString name = info.filePath.section(QLatin1Char('/'), -1);
            contents->insert(name, reader.fileData(info.filePath));
        }
    }
    g_zipCache.insert(relative, contents);
    return contents;
}

std::shared_ptr<QHash<QString, QByteArray>> zipContents(const QString &themeId)
{
    return zipFileContents(QStringLiteral("icons/%1.zip").arg(themeId));
}

class SvgIconEngine : public QIconEngine
{
public:
    SvgIconEngine(QByteArray off, QByteArray on) : m_off(std::move(off)), m_on(std::move(on)) {}

    QIconEngine *clone() const override { return new SvgIconEngine(m_off, m_on); }

    void paint(QPainter *painter, const QRect &rect, QIcon::Mode mode, QIcon::State state) override
    {
        if (mode == QIcon::Disabled) {
            const QPixmap pm = pixmap(rect.size() * painter->device()->devicePixelRatio(), mode, state);
            painter->drawPixmap(rect, pm);
            return;
        }
        render(painter, QRectF(rect), state);
    }

    QPixmap pixmap(const QSize &size, QIcon::Mode mode, QIcon::State state) override
    {
        if (size.isEmpty())
            return {};
        QPixmap pm(size);
        pm.fill(Qt::transparent);
        {
            QPainter painter(&pm);
            render(&painter, QRectF(QPointF(0, 0), QSizeF(size)), state);
        }
        if (mode == QIcon::Disabled && QApplication::instance()) {
            QStyleOption option;
            option.palette = QApplication::palette();
            return QApplication::style()->generatedIconPixmap(QIcon::Disabled, pm, &option);
        }
        return pm;
    }

    QPixmap scaledPixmap(const QSize &size, QIcon::Mode mode, QIcon::State state, qreal scale) override
    {
        QPixmap pm = pixmap(size * scale, mode, state);
        pm.setDevicePixelRatio(scale);
        return pm;
    }

private:
    void render(QPainter *painter, const QRectF &rect, QIcon::State state)
    {
        const bool useOn = state == QIcon::On && !m_on.isEmpty();
        std::unique_ptr<QSvgRenderer> &cached = useOn ? m_rendererOn : m_rendererOff;
        if (!cached)
            cached = std::make_unique<QSvgRenderer>(useOn ? m_on : m_off);
        if (!cached->isValid())
            return;
        painter->save();
        painter->setRenderHint(QPainter::Antialiasing, true);
        cached->render(painter, rect);
        painter->restore();
    }

    QByteArray m_off;
    QByteArray m_on;
    std::unique_ptr<QSvgRenderer> m_rendererOff;
    std::unique_ptr<QSvgRenderer> m_rendererOn;
};

class OverflowIconEngine : public QIconEngine
{
public:
    QIconEngine *clone() const override { return new OverflowIconEngine; }

    void paint(QPainter *painter, const QRect &rect, QIcon::Mode mode, QIcon::State) override
    {
        static QByteArray templ;
        if (templ.isEmpty()) {
            QFile file(assetPath(QStringLiteral("icons/toolbar_overflow.svg")));
            if (file.open(QIODevice::ReadOnly))
                templ = file.readAll();
        }
        const QPalette pal = QApplication::palette();
        const QColor color = pal.color(mode == QIcon::Disabled ? QPalette::Disabled : QPalette::Active,
                                       QPalette::ButtonText);
        QByteArray data = templ;
        data.replace("__COLOR__", color.name().toLatin1());
        QSvgRenderer renderer(data);
        if (!renderer.isValid())
            return;
        painter->save();
        painter->setRenderHint(QPainter::Antialiasing, true);
        renderer.render(painter, QRectF(rect));
        painter->restore();
    }

    QPixmap pixmap(const QSize &size, QIcon::Mode mode, QIcon::State state) override
    {
        QPixmap pm(size);
        pm.fill(Qt::transparent);
        QPainter painter(&pm);
        paint(&painter, QRect(QPoint(0, 0), size), mode, state);
        return pm;
    }
};

} // namespace

void setTheme(const QString &themeId)
{
    QMutexLocker locker(&g_mutex);
    g_theme = themeId.isEmpty() ? QLatin1String(FallbackTheme) : themeId;
}

QString theme()
{
    QMutexLocker locker(&g_mutex);
    return g_theme;
}

QByteArray fileBytes(const QString &fileName)
{
    QMutexLocker locker(&g_mutex);
    const auto themed = zipContents(g_theme);
    auto it = themed->constFind(fileName);
    if (it != themed->cend())
        return *it;
    if (g_theme != QLatin1String(FallbackTheme)) {
        const auto fallback = zipContents(QLatin1String(FallbackTheme));
        auto jt = fallback->constFind(fileName);
        if (jt != fallback->cend())
            return *jt;
    }
    return {};
}

ThumbnailLayout thumbnailLayout()
{
    // theme.json только из zip текущей темы (без flat): у темы без файла - встроенный шаблон.
    ThumbnailLayout layout;
    QByteArray raw;
    {
        QMutexLocker locker(&g_mutex);
        raw = zipContents(g_theme)->value(QStringLiteral("theme.json"));
    }
    const QJsonObject section = QJsonDocument::fromJson(raw).object().value(QStringLiteral("thumbnail")).toObject();
    if (section.isEmpty())
        return layout;
    const auto rect = [&section](const char *key, QRectF fallback) {
        const QJsonArray values = section.value(QLatin1String(key)).toArray();
        if (values.size() != 4)
            return fallback;
        for (const QJsonValue &value : values)
            if (!value.isDouble())
                return fallback;
        if (values.at(2).toDouble() <= 0 || values.at(3).toDouble() <= 0)
            return fallback;
        return QRectF(values.at(0).toDouble(), values.at(1).toDouble(), values.at(2).toDouble(), values.at(3).toDouble());
    };
    layout.viewBox = rect("viewBox", layout.viewBox);
    layout.hole = rect("hole", layout.hole);
    for (const auto &[key, target] : {std::pair{"overlay", &layout.overlay}, std::pair{"underlay", &layout.underlay}}) {
        const QJsonValue value = section.value(QLatin1String(key));
        if (value.isNull())
            target->clear();
        else if (value.isString() && !value.toString().isEmpty() && !value.toString().contains(QLatin1Char('/'))
                 && !value.toString().contains(QLatin1Char('\\')))
            *target = value.toString();
    }
    return layout;
}

QByteArray keyBytes(const QString &key)
{
    const QString file = files().value(key);
    return file.isEmpty() ? QByteArray() : fileBytes(file);
}

QIcon icon(const QString &key)
{
    const QByteArray data = keyBytes(key);
    if (data.isEmpty())
        return {};
    return QIcon(new SvgIconEngine(data, {}));
}

QIcon toggleIcon(const QString &key)
{
    const QByteArray data = keyBytes(key);
    if (data.isEmpty())
        return {};
    return QIcon(new SvgIconEngine(data, keyBytes(key + QStringLiteral("_on"))));
}

QIcon overflowIcon()
{
    return QIcon(new OverflowIconEngine);
}

// --- Иконки пользовательских панелей ---------------------------------------------------------

QString userIconsDir()
{
    return paths::dataDir() + QStringLiteral("/custom_icons");
}

QStringList packNames(const QString &pack)
{
    // Только имена файлов, без каталогов.
    QStringList out;
    QMutexLocker locker(&g_mutex);
    const auto contents = zipFileContents(QStringLiteral("custom/%1.zip").arg(pack));
    for (auto it = contents->cbegin(); it != contents->cend(); ++it) {
        const QString lower = it.key().toLower();
        if (lower.endsWith(QLatin1String(".svg")) || lower.endsWith(QLatin1String(".png")))
            out.append(it.key());
    }
    out.sort();
    return out;
}

QStringList userIconNames()
{
    const QDir dir(userIconsDir());
    QStringList out = dir.entryList({QStringLiteral("*.svg"), QStringLiteral("*.png")}, QDir::Files, QDir::Name);
    return out;
}

QByteArray packBytes(const QString &pack, const QString &fileName)
{
    const QString base = QFileInfo(fileName).fileName();
    if (base.isEmpty())
        return {};
    {
        QMutexLocker locker(&g_mutex);
        const auto contents = zipFileContents(QStringLiteral("custom/%1.zip").arg(pack));
        const auto it = contents->constFind(base);
        if (it != contents->cend())
            return *it;
    }
    // Монохромный пак: затем свои иконки пользователя.
    if (pack == QLatin1String("mono")) {
        QFile file(userIconsDir() + QLatin1Char('/') + base);
        if (file.open(QIODevice::ReadOnly))
            return file.readAll();
    }
    return {};
}

QByteArray tintCurrentColor(const QByteArray &data)
{
    if (!data.contains("currentColor") && !data.contains("currentcolor"))
        return data;
    const QByteArray color =
        QApplication::instance() ? QApplication::palette().color(QPalette::Active, QPalette::ButtonText).name().toLatin1()
                                 : QByteArray("#000000");
    QByteArray out = data;
    out.replace("currentColor", color);
    out.replace("currentcolor", color);
    return out;
}

namespace {

// Поля иконке пака 24x24.
QByteArray padPackViewBox(const QByteArray &data)
{
    static const QRegularExpression re(QStringLiteral("viewBox\\s*=\\s*([\"'])0\\s+0\\s+24\\s+24\\1"));
    QString text = QString::fromUtf8(data);
    const QRegularExpressionMatch m = re.match(text);
    if (!m.hasMatch())
        return data;
    text.replace(m.capturedStart(), m.capturedLength(), QStringLiteral("viewBox=\"-3 -3 30 30\""));
    return text.toUtf8();
}

} // namespace

QIcon iconFromBytes(const QByteArray &data)
{
    if (data.isEmpty())
        return {};
    if (QSvgRenderer(data).isValid())
        return QIcon(new SvgIconEngine(data, {}));
    QPixmap pixmap;
    if (!pixmap.loadFromData(data))
        return {};
    return QIcon(pixmap);
}

QIcon customIcon(const QString &spec)
{
    const QString s = spec.trimmed();
    QString kind;
    QString value;
    if (s.isEmpty()) {
        kind = QStringLiteral("empty");
    } else if (s.startsWith(QLatin1String("theme:"))) {
        kind = QStringLiteral("theme"), value = s.mid(6);
    } else if (s.startsWith(QLatin1String("pack:"))) {
        kind = QStringLiteral("pack"), value = s.mid(5);
    } else if (s.startsWith(QLatin1String("color:"))) {
        kind = QStringLiteral("color"), value = s.mid(6);
    } else if (s.startsWith(QLatin1String("file:"))) {
        kind = QStringLiteral("file"), value = s.mid(5);
    } else if (s.contains(QLatin1Char('/')) || s.contains(QLatin1Char('\\')) ||
               s.toLower().endsWith(QLatin1String(".svg")) || s.toLower().endsWith(QLatin1String(".png"))) {
        kind = QStringLiteral("file"), value = s;  // старый формат: путь
    } else {
        kind = QStringLiteral("theme"), value = s;  // старый формат: ключ темы
    }
    QIcon result;
    if (kind == QLatin1String("theme") && !value.isEmpty()) {
        result = icon(value);
    } else if ((kind == QLatin1String("pack") || kind == QLatin1String("color")) && !value.isEmpty()) {
        const QByteArray data = packBytes(kind == QLatin1String("pack") ? QStringLiteral("mono") : QStringLiteral("color"), value);
        if (!data.isEmpty())
            result = iconFromBytes(padPackViewBox(tintCurrentColor(data)));
    } else if (kind == QLatin1String("file") && !value.isEmpty()) {
        QFile file(value);
        if (file.open(QIODevice::ReadOnly))
            result = iconFromBytes(padPackViewBox(tintCurrentColor(file.readAll())));
        else
            result = QIcon(value);
    }
    return result.isNull() ? icon(QStringLiteral("command")) : result;
}

QStringList keys()
{
    QStringList out = files().keys();
    out.sort();
    return out;
}

} // namespace dno::icons
