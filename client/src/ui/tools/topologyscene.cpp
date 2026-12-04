#include "ui/tools/topologyscene.h"
#include "ui/common/icons.h"

#include <QApplication>
#include <QGraphicsPolygonItem>
#include <QGraphicsSceneMouseEvent>
#include <QFontMetricsF>
#include <QFrame>
#include <QGraphicsSceneHoverEvent>
#include <QLinearGradient>
#include <QPainterPathStroker>
#include <QRadialGradient>
#include <QKeyEvent>
#include <QPainter>
#include <QPalette>
#include <QSvgRenderer>
#include <QTimer>
#include <QWheelEvent>

#include <algorithm>
#include <cmath>
#include <memory>

namespace dno {

namespace {

constexpr double Pi = 3.14159265358979323846;

QColor mixColor(const QColor &from, const QColor &to, double t)
{
    // t = 0 - цвет from, t = 1 - цвет to.
    const auto blend = [t](float x, float y) { return x + (y - x) * float(t); };
    return QColor::fromRgbF(blend(from.redF(), to.redF()), blend(from.greenF(), to.greenF()),
                            blend(from.blueF(), to.blueF()));
}

QColor withAlpha(QColor color, int alpha)
{
    color.setAlpha(alpha);
    return color;
}

bool darkPalette(const QPalette &palette)
{
    return palette.color(QPalette::Base).lightnessF() < 0.5;
}

QFont nameFont()
{
    QFont font = QApplication::font();
    font.setPointSizeF(9);
    font.setBold(true);
    return font;
}

QFont ipFont()
{
    QFont font = QApplication::font();
    font.setPointSizeF(8);
    return font;
}

QSvgRenderer *iconRenderer(const QString &key)
{
    // Рендереры кэшируются по (тема, ключ): при смене темы старые записи не находятся.
    static QHash<QString, std::shared_ptr<QSvgRenderer>> cache;
    if (key.isEmpty())
        return nullptr;
    const QString cacheKey = icons::theme() + QLatin1Char('\n') + key;
    if (auto it = cache.constFind(cacheKey); it != cache.cend())
        return it->get();
    const QByteArray data = icons::fileBytes(key + QStringLiteral(".svg"));
    if (data.isEmpty())
        return nullptr;
    auto renderer = std::make_shared<QSvgRenderer>(data);
    if (!renderer->isValid())
        return nullptr;
    cache.insert(cacheKey, renderer);
    return renderer.get();
}

QString defaultIconKey(const QString &type)
{
    static const QHash<QString, QString> keys = {
        {QStringLiteral("network"), QStringLiteral("topo_network")}, {QStringLiteral("router"), QStringLiteral("topo_router")},
        {QStringLiteral("host"), QStringLiteral("topo_host")},       {QStringLiteral("local"), QStringLiteral("topo_local")},
        {QStringLiteral("unknown"), QStringLiteral("topo_unknown")},
    };
    return keys.value(type);
}

void paintGlyph(QPainter *painter, QSvgRenderer *renderer, QPointF center, double glyph, const QColor &accent)
{
    // Иконка узла; без иконки - точка акцентного цвета.
    if (renderer) {
        renderer->render(painter, QRectF(center.x() - glyph / 2, center.y() - glyph / 2, glyph, glyph));
        return;
    }
    painter->setPen(Qt::NoPen);
    painter->setBrush(accent);
    painter->drawEllipse(center, glyph / 5, glyph / 5);
}

void paintBadge(QPainter *painter, QPointF center, double diameter, const QColor &accent, QSvgRenderer *renderer,
                double glyph, int lightAlpha = 46, int darkAlpha = 72)
{
    // Значок типа: круг акцентного цвета с иконкой.
    painter->setPen(Qt::NoPen);
    painter->setBrush(withAlpha(accent, darkPalette(QApplication::palette()) ? darkAlpha : lightAlpha));
    painter->drawEllipse(center, diameter / 2, diameter / 2);
    paintGlyph(painter, renderer, center, glyph, accent);
}

void paintSoftShadow(QPainter *painter, const QRectF &rect, double radius, bool ellipse)
{
    // Мягкая тень без QGraphicsEffect: несколько расширяющихся полупрозрачных слоёв со сдвигом вниз.
    const int alpha = darkPalette(QApplication::palette()) ? 34 : 11;
    painter->setPen(Qt::NoPen);
    for (int i = 1; i <= 4; ++i) {
        painter->setBrush(QColor(0, 0, 0, alpha));
        const QRectF layer = rect.adjusted(-i * 0.75, -i * 0.25 + 1.5, i * 0.75, i * 0.75 + 1.5);
        if (ellipse)
            painter->drawEllipse(layer);
        else
            painter->drawRoundedRect(layer, radius + i * 0.75, radius + i * 0.75);
    }
}

QColor edgeColor(const QString &kind)
{
    // Цвета связей - смесь текста или акцента с фоном: видны в светлой и тёмной теме.
    const QPalette palette = QApplication::palette();
    const QColor base = palette.color(QPalette::Base);
    const QColor text = palette.color(QPalette::Text);
    if (kind == QLatin1String("group"))
        return mixColor(topologyAccent(QStringLiteral("network")), base, 0.3);
    if (kind == QLatin1String("unknown"))
        return mixColor(text, base, 0.62);
    if (kind == QLatin1String("hypothesis"))
        return mixColor(topologyAccent(QStringLiteral("router")), base, 0.25);
    return mixColor(text, base, 0.45);
}

void applyDashes(QPen &pen, const QString &kind, const QString &style, bool highlighted, bool ants, double phase)
{
    // Шаблоны штрихов - в толщинах пера; штрих почти нулевой длины с круглым концом - точка.
    const bool neon = style == QLatin1String("neon");
    if (kind == QLatin1String("group")) {
        pen.setDashPattern({0.01, neon ? 3.0 : 2.6});
    } else if (kind == QLatin1String("unknown")) {
        pen.setDashPattern(neon ? QList<qreal>{3.0, 3.0} : QList<qreal>{4.0, 3.0});
    } else if (kind == QLatin1String("hypothesis")) {
        pen.setDashPattern(neon ? QList<qreal>{5.0, 3.0, 0.01, 3.0} : QList<qreal>{6.0, 3.0, 0.01, 3.0});
    } else if (ants && highlighted) {
        // Отрицательный сдвиг пунктира ведёт штрихи к цели.
        pen.setDashPattern({NetworkEdge::Dash, NetworkEdge::Gap});
        pen.setDashOffset(-std::fmod(phase, NetworkEdge::Dash + NetworkEdge::Gap));
    }
}

QPen edgePen(const QString &kind, const QString &style, bool highlighted, bool ants, double phase)
{
    const double width = style == QLatin1String("flat") ? 1.4 : style == QLatin1String("icons") ? 1.6 : 1.5;
    QPen pen(highlighted ? topologyHighlight() : edgeColor(kind), highlighted ? 2.4 : width);
    pen.setCapStyle(Qt::RoundCap);
    pen.setJoinStyle(Qt::RoundJoin);
    applyDashes(pen, kind, style, highlighted, ants, phase);
    return pen;
}

QPen neonPen(const QString &kind, bool highlighted, bool ants, double phase, QPointF start, QPointF end,
             const QColor &from, const QColor &to)
{
    // Линия neon - градиент от цвета источника к цвету цели.
    QLinearGradient gradient(start, end);
    gradient.setColorAt(0, withAlpha(from, 230));
    gradient.setColorAt(1, withAlpha(to, 230));
    const double width = highlighted ? 2.6 : kind == QLatin1String("group") ? 1.4 : 2.0;
    QPen pen(QBrush(gradient), width, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
    applyDashes(pen, kind, QStringLiteral("neon"), highlighted, ants, phase);
    return pen;
}

QPolygonF arrowHead(QPointF tip, double angle, double size, double notch = 0.62, double spread = Pi / 7.5)
{
    // Шеврон: острие, два крыла и выемка между ними (notch около cos(spread) - треугольник).
    const QPointF left(tip.x() - std::cos(angle - spread) * size, tip.y() - std::sin(angle - spread) * size);
    const QPointF right(tip.x() - std::cos(angle + spread) * size, tip.y() - std::sin(angle + spread) * size);
    const QPointF back(tip.x() - std::cos(angle) * size * notch, tip.y() - std::sin(angle) * size * notch);
    return QPolygonF({tip, left, back, right});
}

bool hasArrow(const QString &kind, const QString &style)
{
    // Принадлежность CIDR - не переход, стрелки у неё нет; у neon направление - маркер на линии.
    return kind != QLatin1String("group") && style != QLatin1String("neon");
}

void paintEdgeMarker(QPainter *painter, QPointF point, const QColor &color)
{
    painter->setPen(Qt::NoPen);
    painter->setBrush(withAlpha(color, 60));
    painter->drawEllipse(point, 6, 6);
    painter->setBrush(color);
    painter->drawEllipse(point, 3, 3);
}

} // namespace

QColor topologyAccent(const QString &nodeType)
{
    // Акцентные цвета типов узлов одинаковы в обеих темах, фон - из палитры.
    static const QHash<QString, QString> colors = {
        {QStringLiteral("network"), QStringLiteral("#3b82f6")}, {QStringLiteral("router"), QStringLiteral("#f59e0b")},
        {QStringLiteral("host"), QStringLiteral("#10b981")},    {QStringLiteral("local"), QStringLiteral("#8b5cf6")},
        {QStringLiteral("unknown"), QStringLiteral("#94a3b8")},
    };
    return QColor(colors.value(nodeType, QStringLiteral("#94a3b8")));
}

QColor topologyHighlight()
{
    return QApplication::palette().color(QPalette::Highlight);
}

QString topologyNodeStyle(const QString &style)
{
    static const QStringList known = {QStringLiteral("scheme"), QStringLiteral("icons"), QStringLiteral("neon"),
                                      QStringLiteral("flat")};
    return known.contains(style) ? style : QStringLiteral("scheme");
}

QPixmap topologyBadge(const QString &nodeType, int size, qreal devicePixelRatio)
{
    QPixmap pixmap(QSize(size, size) * devicePixelRatio);
    pixmap.setDevicePixelRatio(devicePixelRatio);
    pixmap.fill(Qt::transparent);
    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setRenderHint(QPainter::SmoothPixmapTransform, true);
    paintBadge(&painter, QPointF(size / 2.0, size / 2.0), size, topologyAccent(nodeType),
               iconRenderer(defaultIconKey(nodeType)), size * 0.62);
    return pixmap;
}

QPixmap topologyEdgeSample(const QString &kind, const QString &styleName, QSize size, qreal devicePixelRatio)
{
    const QString style = topologyNodeStyle(styleName);
    QPixmap pixmap(size * devicePixelRatio);
    pixmap.setDevicePixelRatio(devicePixelRatio);
    pixmap.fill(Qt::transparent);
    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::Antialiasing, true);
    const double y = size.height() / 2.0;
    const QPointF start(3, y);
    const QPointF tip(size.width() - 3, y);
    constexpr double head = 8.0;
    if (style == QLatin1String("neon")) {
        // Образец neon - цвет вида связи, свечение и маркер, как на карте.
        const QColor color = kind == QLatin1String("group") ? edgeColor(kind) : edgeColor(kind).lighter(110);
        if (kind != QLatin1String("group")) {
            painter.setPen(QPen(withAlpha(color, 45), 5, Qt::SolidLine, Qt::RoundCap));
            painter.drawLine(start, tip);
        }
        painter.setPen(neonPen(kind, false, false, 0, start, tip, color, color));
        painter.drawLine(start, tip);
        if (kind != QLatin1String("group"))
            paintEdgeMarker(&painter, QPointF(size.width() * 0.55, y), color);
        return pixmap;
    }
    const QPen pen = edgePen(kind, style, false, false, 0);
    const bool arrow = hasArrow(kind, style);
    const bool triangle = style == QLatin1String("flat");
    painter.setPen(pen);
    painter.drawLine(start, arrow ? QPointF(tip.x() - head * (triangle ? 0.75 : 0.62), y) : tip);
    if (arrow) {
        painter.setPen(Qt::NoPen);
        painter.setBrush(pen.color());
        painter.drawPolygon(triangle ? arrowHead(tip, 0, head, 0.87, Pi / 6) : arrowHead(tip, 0, head));
    }
    return pixmap;
}

// --- Узел ----------------------------------------------------------------------------------

NetworkNode::NetworkNode(const QString &id, const QString &nodeName, const QString &nodeIp, const QString &type,
                         const QString &displayMode, const QString &key)
    : QGraphicsRectItem(-Width / 2, -Height / 2, Width, Height), nodeId(id), name(nodeName), ip(nodeIp), nodeType(type),
      m_displayMode(topologyNodeStyle(displayMode)), m_iconKey(key.isEmpty() ? defaultIconKey(type) : key)
{
    static quint64 counter = 0;
    creationIndex = ++counter;
    setFlags(ItemIsMovable | ItemIsSelectable | ItemSendsGeometryChanges);
    setAcceptHoverEvents(true);
    setBrush(Qt::NoBrush);
    setPen(Qt::NoPen);
    refreshTheme();
}

NetworkScene *NetworkNode::networkScene() const
{
    return qobject_cast<NetworkScene *>(scene());
}

QPointF NetworkNode::halfSize() const
{
    return {rect().width() / 2, rect().height() / 2};
}

QPointF NetworkNode::anchorPoint() const
{
    // Связи сходятся к центру узла, а в стиле icons - к центру круга иконки.
    if (m_displayMode == QLatin1String("icons") && m_iconRect)
        return mapToScene(m_iconRect->center());
    return scenePos();
}

double NetworkNode::reach(double ux, double uy) const
{
    // Расстояние от точки связи до края узла по направлению (ux, uy) с небольшим зазором.
    if (m_displayMode == QLatin1String("icons") && m_iconRect)
        return IconSize / 2 + 4;
    const double gap = m_displayMode == QLatin1String("neon") ? 6 : m_displayMode == QLatin1String("flat") ? 2 : 4;
    const QPointF half = halfSize() + QPointF(gap, gap);
    const double ax = std::abs(ux);
    const double ay = std::abs(uy);
    return ax < 1e-9 ? half.y() : ay < 1e-9 ? half.x() : std::min(half.x() / ax, half.y() / ay);
}

void NetworkNode::updateGeometryForMode()
{
    m_iconRect.reset();
    m_labelRect.reset();
    if (m_displayMode == QLatin1String("neon")) {
        setRect(-PillWidth / 2, -PillHeight / 2, PillWidth, PillHeight);
        return;
    }
    if (m_displayMode == QLatin1String("flat")) {
        setRect(-FlatWidth / 2, -FlatHeight / 2, FlatWidth, FlatHeight);
        return;
    }
    if (m_displayMode != QLatin1String("icons")) {
        setRect(-Width / 2, -Height / 2, Width, Height);
        return;
    }
    // Круг иконки сверху, плашка подписи снизу; rect покрывает обе части, чтобы клики
    // попадали и в подпись.
    const QFontMetricsF nameMetrics(nameFont());
    const QFontMetricsF ipMetrics(ipFont());
    const double textWidth = std::max(nameMetrics.horizontalAdvance(name), ipMetrics.horizontalAdvance(ip));
    const double labelWidth = std::min(textWidth + LabelPad * 2, IconMaxWidth);
    const double labelHeight = nameMetrics.height() + (ip.isEmpty() ? 0.0 : ipMetrics.height()) + 4;
    const double totalWidth = std::max(IconSize + 8, labelWidth);
    const double totalHeight = IconSize + IconGap + labelHeight + 2;
    setRect(-totalWidth / 2, -totalHeight / 2, totalWidth, totalHeight);
    const double top = -totalHeight / 2;
    m_iconRect = QRectF(-IconSize / 2, top, IconSize, IconSize);
    m_labelRect = QRectF(-labelWidth / 2, top + IconSize + IconGap, labelWidth, labelHeight);
}

void NetworkNode::updateLabel(const std::optional<QString> &newName, const std::optional<QString> &newIp)
{
    if (newName)
        name = *newName;
    if (newIp)
        ip = *newIp;
    setToolTip(ip.isEmpty() || ip == name ? name : name + QLatin1Char('\n') + ip);
    updateGeometryForMode();
    update();
    // В стиле icons бокс мог вырасти под длинную подпись: рёбра подрезаются заново.
    if (m_displayMode == QLatin1String("icons")) {
        if (NetworkScene *owner = networkScene(); owner && !owner->edgeUpdatesSuspended())
            owner->updateNodeEdges(nodeId);
    }
}

void NetworkNode::setDisplayMode(const QString &mode, const QString &key)
{
    m_displayMode = topologyNodeStyle(mode);
    if (!key.isEmpty())
        m_iconKey = key;
    refreshTheme();
}

void NetworkNode::setIconKey(const QString &key)
{
    if (!key.isEmpty())
        m_iconKey = key;
    m_iconRenderer = iconRenderer(m_iconKey);
    update();
}

void NetworkNode::refreshTheme()
{
    m_iconRenderer = iconRenderer(m_iconKey);
    setToolTip(ip.isEmpty() || ip == name ? name : name + QLatin1Char('\n') + ip);
    updateGeometryForMode();
    update();
}

QRectF NetworkNode::boundingRect() const
{
    // Запас под тень и свечение.
    return rect().adjusted(-9, -9, 9, 10);
}

void NetworkNode::paintLabels(QPainter *painter, const QRectF &area, Qt::Alignment align) const
{
    const QPalette palette = QApplication::palette();
    const QFont nf = nameFont();
    const QFont ipf = ipFont();
    const QFontMetricsF nameMetrics(nf);
    const QFontMetricsF ipMetrics(ipf);
    const double total = nameMetrics.height() + (ip.isEmpty() ? 0.0 : ipMetrics.height());
    double y = area.center().y() - total / 2;
    painter->setFont(nf);
    painter->setPen(palette.color(QPalette::Text));
    painter->drawText(QRectF(area.left(), y, area.width(), nameMetrics.height()), align | Qt::AlignVCenter,
                      nameMetrics.elidedText(name, Qt::ElideRight, area.width()));
    if (ip.isEmpty())
        return;
    y += nameMetrics.height();
    painter->setFont(ipf);
    painter->setPen(mixColor(palette.color(QPalette::Text), palette.color(QPalette::Base), 0.4));
    painter->drawText(QRectF(area.left(), y, area.width(), ipMetrics.height()), align | Qt::AlignVCenter,
                      ipMetrics.elidedText(ip, Qt::ElideMiddle, area.width()));
}

void NetworkNode::paint(QPainter *painter, const QStyleOptionGraphicsItem *, QWidget *)
{
    painter->save();
    painter->setRenderHint(QPainter::Antialiasing, true);
    painter->setRenderHint(QPainter::SmoothPixmapTransform, true);
    if (m_displayMode == QLatin1String("icons") && m_iconRect)
        paintIcon(painter);
    else if (m_displayMode == QLatin1String("neon"))
        paintNeon(painter);
    else if (m_displayMode == QLatin1String("flat"))
        paintFlat(painter);
    else
        paintCard(painter);
    painter->restore();
}

// Во всех стилях подсвеченный путь - цветом выделения палитры, выделенный узел - своим акцентом.

void NetworkNode::paintCard(QPainter *painter) const
{
    const QPalette palette = QApplication::palette();
    const bool dark = darkPalette(palette);
    const QColor base = palette.color(QPalette::Base);
    const QColor accent = topologyAccent(nodeType);
    const bool marked = m_highlighted || isSelected();
    const QColor ring = m_highlighted ? topologyHighlight() : accent;
    const QRectF card = rect();
    paintSoftShadow(painter, card, CardRadius, false);
    if (marked) {
        painter->setBrush(Qt::NoBrush);
        painter->setPen(QPen(withAlpha(ring, 90), 7));
        painter->drawRoundedRect(card, CardRadius, CardRadius);
    }
    QLinearGradient fill(card.topLeft(), card.bottomLeft());
    fill.setColorAt(0, mixColor(base, accent, dark ? 0.08 : 0.03));
    fill.setColorAt(1, mixColor(base, accent, dark ? 0.16 : 0.09));
    painter->setBrush(fill);
    painter->setPen(marked ? QPen(ring, 2.0) : QPen(withAlpha(accent, m_hovered ? 235 : 150), 1.2));
    painter->drawRoundedRect(card, CardRadius, CardRadius);
    const double left = card.left() + CardPad;
    paintBadge(painter, QPointF(left + BadgeSize / 2, card.center().y()), BadgeSize, accent, m_iconRenderer, BadgeGlyph);
    const double textLeft = left + BadgeSize + CardPad;
    paintLabels(painter, QRectF(textLeft, card.top(), card.right() - CardPad - textLeft, card.height()), Qt::AlignLeft);
}

void NetworkNode::paintIcon(QPainter *painter) const
{
    const QPalette palette = QApplication::palette();
    const bool dark = darkPalette(palette);
    const QColor base = palette.color(QPalette::Base);
    const QColor accent = topologyAccent(nodeType);
    const bool marked = m_highlighted || isSelected();
    const QColor ring = m_highlighted ? topologyHighlight() : accent;
    const QRectF halo = *m_iconRect;
    const QPointF center = halo.center();
    const double radius = IconSize / 2;
    paintSoftShadow(painter, halo, radius, true);
    if (marked) {
        painter->setBrush(Qt::NoBrush);
        painter->setPen(QPen(withAlpha(ring, 90), 7));
        painter->drawEllipse(center, radius, radius);
    }
    QRadialGradient fill(center - QPointF(0, radius * 0.4), radius * 1.4);
    fill.setColorAt(0, mixColor(base, accent, dark ? 0.12 : 0.04));
    fill.setColorAt(1, mixColor(base, accent, dark ? 0.24 : 0.14));
    painter->setBrush(fill);
    painter->setPen(marked ? QPen(ring, 2.5) : QPen(withAlpha(accent, m_hovered ? 235 : 170), 1.5));
    painter->drawEllipse(center, radius, radius);
    paintGlyph(painter, m_iconRenderer, center, IconGlyph, accent);
    if (m_labelRect) {
        // Плашка подписи закрывает проходящие под ней линии.
        painter->setBrush(withAlpha(base, 235));
        painter->setPen(marked ? QPen(withAlpha(ring, 200), 1.2) : QPen(mixColor(palette.color(QPalette::Text), base, 0.85), 1.0));
        painter->drawRoundedRect(*m_labelRect, 6, 6);
        paintLabels(painter, m_labelRect->adjusted(LabelPad, 0, -LabelPad, 0), Qt::AlignHCenter);
    }
}

void NetworkNode::paintNeon(QPainter *painter) const
{
    const QPalette palette = QApplication::palette();
    const bool dark = darkPalette(palette);
    const QColor base = palette.color(QPalette::Base);
    const QColor accent = topologyAccent(nodeType);
    const bool marked = m_highlighted || isSelected();
    const QColor ring = m_highlighted ? topologyHighlight() : accent;
    const QRectF pill = rect();
    const double radius = pill.height() / 2;
    // Свечение - два широких полупрозрачных контура.
    painter->setBrush(Qt::NoBrush);
    const int glow = marked ? 2 : m_hovered ? 1 : 0;
    painter->setPen(QPen(withAlpha(ring, 14 + glow * 8), 14));
    painter->drawRoundedRect(pill, radius, radius);
    painter->setPen(QPen(withAlpha(ring, 30 + glow * 15), 7));
    painter->drawRoundedRect(pill, radius, radius);
    QLinearGradient border(pill.topLeft(), pill.topRight());
    border.setColorAt(0, ring);
    border.setColorAt(1, withAlpha(ring, 90));
    painter->setBrush(withAlpha(mixColor(base, accent, dark ? 0.1 : 0.04), 240));
    painter->setPen(QPen(QBrush(border), marked ? 2.0 : 1.4));
    painter->drawRoundedRect(pill, radius, radius);
    paintBadge(painter, QPointF(pill.left() + radius, pill.center().y()), (radius - 5) * 2, accent, m_iconRenderer, 22, 55, 90);
    const double textLeft = pill.left() + pill.height() + 2;
    paintLabels(painter, QRectF(textLeft, pill.top(), pill.right() - 14 - textLeft, pill.height()), Qt::AlignLeft);
}

void NetworkNode::paintFlat(QPainter *painter) const
{
    const QPalette palette = QApplication::palette();
    const QColor base = palette.color(QPalette::Base);
    const QColor text = palette.color(QPalette::Text);
    const QColor accent = topologyAccent(nodeType);
    const bool marked = m_highlighted || isSelected();
    const QColor ring = m_highlighted ? topologyHighlight() : accent;
    const QRectF box = rect();
    constexpr double radius = 6;
    painter->setBrush(base);
    painter->setPen(marked ? QPen(ring, 2.0) : QPen(m_hovered ? withAlpha(accent, 200) : mixColor(text, base, 0.82), 1.0));
    painter->drawRoundedRect(box, radius, radius);
    // Полоса типа по левому краю, обрезанная скруглением блока.
    QPainterPath clip;
    clip.addRoundedRect(box, radius, radius);
    painter->save();
    painter->setClipPath(clip);
    painter->fillRect(QRectF(box.left(), box.top(), 4, box.height()), accent);
    painter->restore();
    paintGlyph(painter, m_iconRenderer, QPointF(box.left() + 23, box.center().y()), 22, accent);
    paintLabels(painter, QRectF(box.left() + 42, box.top(), box.width() - 50, box.height()), Qt::AlignLeft);
}

void NetworkNode::setHighlighted(bool on)
{
    m_highlighted = on;
    // Узлы подсвеченного пути - поверх соседей.
    setZValue(on ? 1 : 0);
    update();
}

void NetworkNode::hoverEnterEvent(QGraphicsSceneHoverEvent *event)
{
    m_hovered = true;
    update();
    QGraphicsRectItem::hoverEnterEvent(event);
}

void NetworkNode::hoverLeaveEvent(QGraphicsSceneHoverEvent *event)
{
    m_hovered = false;
    update();
    QGraphicsRectItem::hoverLeaveEvent(event);
}

QVariant NetworkNode::itemChange(GraphicsItemChange change, const QVariant &value)
{
    if (change == ItemPositionHasChanged) {
        if (NetworkScene *owner = networkScene(); owner && !owner->edgeUpdatesSuspended())
            owner->updateNodeEdges(nodeId);
    }
    if (change == ItemSelectedHasChanged)
        update();
    return QGraphicsRectItem::itemChange(change, value);
}

// Групповое перетаскивание: нажатие запоминает позиции всех выделенных узлов, движение
// сдвигает их вместе с этим. Alt при перетаскивании подсети тянет за ней её хосты, пока
// Alt зажат; после отпускания Alt хосты остаются на месте.

void NetworkNode::mousePressEvent(QGraphicsSceneMouseEvent *event)
{
    if (event->button() == Qt::LeftButton) {
        m_dragStart = pos();
        if (NetworkScene *owner = networkScene()) {
            for (NetworkNode *node : std::as_const(owner->nodes)) {
                if (node != this && node->isSelected())
                    node->m_dragStart = node->pos();
            }
        }
        m_altFollowers.clear();
    }
    QGraphicsRectItem::mousePressEvent(event);
}

void NetworkNode::mouseMoveEvent(QGraphicsSceneMouseEvent *event)
{
    NetworkScene *owner = networkScene();
    if (m_dragStart && (flags() & ItemIsMovable) && owner) {
        const QPointF delta = pos() - *m_dragStart;
        if (std::abs(delta.x()) > 1e-6 || std::abs(delta.y()) > 1e-6) {
            for (NetworkNode *node : std::as_const(owner->nodes)) {
                if (node != this && node->m_dragStart && node->isSelected())
                    node->setPos(*node->m_dragStart + delta);
            }
        }
        if (nodeType == QLatin1String("network")) {
            const bool altDown = event->modifiers() & Qt::AltModifier;
            if (altDown && m_altFollowers.isEmpty()) {
                for (NetworkEdge *edge : std::as_const(owner->edges)) {
                    if (edge->source == this && edge->target->nodeType == QLatin1String("host"))
                        m_altFollowers.append(edge->target);
                    else if (edge->target == this && edge->source->nodeType == QLatin1String("host"))
                        m_altFollowers.append(edge->source);
                }
            }
            // Сдвиг от прошлого события: после повторного Alt продолжение без скачка.
            if (altDown && !m_altFollowers.isEmpty()) {
                const QPointF step = event->scenePos() - event->lastScenePos();
                if (!step.isNull()) {
                    for (NetworkNode *node : std::as_const(m_altFollowers))
                        node->setPos(node->pos() + step);
                }
            }
        }
    }
    QGraphicsRectItem::mouseMoveEvent(event);
}

void NetworkNode::mouseReleaseEvent(QGraphicsSceneMouseEvent *event)
{
    if (NetworkScene *owner = networkScene()) {
        for (NetworkNode *node : std::as_const(owner->nodes))
            node->m_dragStart.reset();
    }
    m_altFollowers.clear();
    QGraphicsRectItem::mouseReleaseEvent(event);
}

// --- Ребро ---------------------------------------------------------------------------------

NetworkEdge::NetworkEdge(NetworkNode *from, NetworkNode *to, const QString &edgeKind)
    : source(from), target(to), kind(edgeKind)
{
    // Наконечник - отдельный элемент: линия может быть пунктирной, стрелка всегда сплошная.
    m_head = new QGraphicsPolygonItem(this);
    m_head->setZValue(0);
    setBrush(Qt::NoBrush);
    setZValue(-10);
    updatePosition();
}

QString NetworkEdge::displayMode() const
{
    return source->displayMode();
}

void NetworkEdge::setStyle(const QString &value)
{
    const QString normalized = value == QLatin1String("plain") ? value : QStringLiteral("ants");
    if (m_style == normalized)
        return;
    m_style = normalized;
    updatePosition();
}

void NetworkEdge::advanceAnts()
{
    // Тик анимации: бегут только подсвеченные рёбра.
    if (!m_highlighted)
        return;
    m_phase = std::fmod(m_phase + AntsStep, Dash + Gap);
    applyPen();
    update();
}

void NetworkEdge::setHighlighted(bool on)
{
    m_highlighted = on;
    applyPen();
    setZValue(on ? -5 : -10);
    updatePosition();
}

void NetworkEdge::applyPen()
{
    const QString mode = displayMode();
    const bool ants = m_style == QLatin1String("ants");
    if (mode == QLatin1String("neon")) {
        const QColor from = m_highlighted ? topologyHighlight() : topologyAccent(source->nodeType);
        const QColor to = m_highlighted ? topologyHighlight() : topologyAccent(target->nodeType);
        setPen(neonPen(kind, m_highlighted, ants, m_phase, m_start, m_end, from, to));
    } else {
        setPen(edgePen(kind, mode, m_highlighted, ants, m_phase));
    }
    setBrush(Qt::NoBrush);
}

QRectF NetworkEdge::boundingRect() const
{
    // Запас под свечение связи и маркер.
    return QGraphicsPathItem::boundingRect().adjusted(-7, -7, 7, 7);
}

QPainterPath NetworkEdge::shape() const
{
    // Широкая полоса вокруг линии: подсказку видно, не целясь в линию толщиной в пиксель.
    QPainterPathStroker stroker;
    stroker.setWidth(10);
    stroker.setCapStyle(Qt::RoundCap);
    return stroker.createStroke(path());
}

void NetworkEdge::paint(QPainter *painter, const QStyleOptionGraphicsItem *option, QWidget *widget)
{
    painter->setRenderHint(QPainter::Antialiasing, true);
    const bool neon = displayMode() == QLatin1String("neon");
    if (neon && (kind != QLatin1String("group") || m_highlighted)) {
        const QColor from = m_highlighted ? topologyHighlight() : topologyAccent(source->nodeType);
        const QColor to = m_highlighted ? topologyHighlight() : topologyAccent(target->nodeType);
        painter->save();
        painter->setBrush(Qt::NoBrush);
        for (const auto &[width, alpha] : {std::pair{10.0, m_highlighted ? 34 : 22}, std::pair{5.0, m_highlighted ? 70 : 45}}) {
            QLinearGradient gradient(m_start, m_end);
            gradient.setColorAt(0, withAlpha(from, alpha));
            gradient.setColorAt(1, withAlpha(to, alpha));
            painter->setPen(QPen(QBrush(gradient), width, Qt::SolidLine, Qt::RoundCap));
            painter->drawPath(path());
        }
        painter->restore();
    } else if (m_highlighted) {
        painter->save();
        painter->setBrush(Qt::NoBrush);
        painter->setPen(QPen(withAlpha(topologyHighlight(), 70), 8, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        painter->drawPath(path());
        painter->restore();
    }
    QGraphicsPathItem::paint(painter, option, widget);
    if (neon && m_marker)
        paintEdgeMarker(painter, *m_marker, m_highlighted ? topologyHighlight() : topologyAccent(target->nodeType));
}

void NetworkEdge::updatePosition()
{
    // Линия и стрелка подрезаются к границам узлов: иначе наконечник прячется под узлом.
    const QString mode = displayMode();
    const QPointF p1 = source->anchorPoint();
    const QPointF p2 = target->anchorPoint();
    const double dx = p2.x() - p1.x();
    const double dy = p2.y() - p1.y();
    const double length = std::hypot(dx, dy);
    m_marker.reset();
    QPainterPath path;
    auto clear = [this, &path] {
        setPath(path);
        m_head->setPolygon(QPolygonF());
    };
    if (length < 1e-6) {
        clear();
        return;
    }
    const bool arrow = hasArrow(kind, mode);
    const double head = m_highlighted ? ArrowSize + 2 : ArrowSize;
    QPointF start;
    QPointF tip;
    double angle = std::atan2(dy, dx);
    double inset = 0.62;  // доля наконечника, на которую линия не доходит до острия

    if (mode == QLatin1String("icons")) {
        // Плавная кривая: касательные вдоль преобладающей оси, концы на окружностях узлов.
        const bool vertical = std::abs(dy) >= std::abs(dx) * 0.35;
        const double r1 = source->reach(0, 1);
        const double r2 = target->reach(0, 1);
        if (std::abs(vertical ? dy : dx) <= r1 + r2) {
            clear();
            return;
        }
        QPointF c1;
        QPointF c2;
        if (vertical) {
            const double sign = dy > 0 ? 1.0 : -1.0;
            start = QPointF(p1.x(), p1.y() + sign * r1);
            tip = QPointF(p2.x(), p2.y() - sign * r2);
            const double middle = (tip.y() - start.y()) / 2;
            c1 = QPointF(start.x(), start.y() + middle);
            c2 = QPointF(tip.x(), tip.y() - middle);
        } else {
            const double sign = dx > 0 ? 1.0 : -1.0;
            start = QPointF(p1.x() + sign * r1, p1.y());
            tip = QPointF(p2.x() - sign * r2, p2.y());
            const double middle = (tip.x() - start.x()) / 2;
            c1 = QPointF(start.x() + middle, start.y());
            c2 = QPointF(tip.x() - middle, tip.y());
        }
        angle = std::atan2(tip.y() - c2.y(), tip.x() - c2.x());
        const QPointF end = arrow ? QPointF(tip.x() - std::cos(angle) * head * inset, tip.y() - std::sin(angle) * head * inset) : tip;
        path.moveTo(start);
        path.cubicTo(c1, c2, end);
    } else if (mode == QLatin1String("flat")) {
        // Прямоугольный соединитель со скруглёнными углами: выход со стороны, обращённой к цели.
        const QPointF h1 = source->halfSize();
        const QPointF h2 = target->halfSize();
        const bool vertical = std::abs(dy) >= std::abs(dx) * 0.5;
        inset = 0.75;
        if (vertical) {
            const double sign = dy > 0 ? 1.0 : -1.0;
            start = QPointF(p1.x(), p1.y() + sign * h1.y());
            tip = QPointF(p2.x(), p2.y() - sign * (h2.y() + 2));
            if ((tip.y() - start.y()) * sign <= head) {
                clear();
                return;
            }
            angle = sign > 0 ? Pi / 2 : -Pi / 2;
            const double middle = (start.y() + tip.y()) / 2;
            const double corner = std::min({8.0, std::abs(tip.x() - start.x()) / 2, std::abs(tip.y() - start.y()) / 4});
            const QPointF end(tip.x(), tip.y() - sign * head * inset);
            path.moveTo(start);
            if (std::abs(tip.x() - start.x()) < 1) {
                path.lineTo(end);
            } else {
                const double side = tip.x() > start.x() ? 1.0 : -1.0;
                path.lineTo(start.x(), middle - sign * corner);
                path.quadTo(start.x(), middle, start.x() + side * corner, middle);
                path.lineTo(tip.x() - side * corner, middle);
                path.quadTo(tip.x(), middle, tip.x(), middle + sign * corner);
                path.lineTo(end);
            }
        } else {
            const double sign = dx > 0 ? 1.0 : -1.0;
            start = QPointF(p1.x() + sign * h1.x(), p1.y());
            tip = QPointF(p2.x() - sign * (h2.x() + 2), p2.y());
            if ((tip.x() - start.x()) * sign <= head) {
                clear();
                return;
            }
            angle = sign > 0 ? 0.0 : Pi;
            const double middle = (start.x() + tip.x()) / 2;
            const double corner = std::min({8.0, std::abs(tip.y() - start.y()) / 2, std::abs(tip.x() - start.x()) / 4});
            const QPointF end(tip.x() - sign * head * inset, tip.y());
            path.moveTo(start);
            if (std::abs(tip.y() - start.y()) < 1) {
                path.lineTo(end);
            } else {
                const double side = tip.y() > start.y() ? 1.0 : -1.0;
                path.lineTo(middle - sign * corner, start.y());
                path.quadTo(middle, start.y(), middle, start.y() + side * corner);
                path.lineTo(middle, tip.y() - side * corner);
                path.quadTo(middle, tip.y(), middle + sign * corner, tip.y());
                path.lineTo(end);
            }
        }
    } else {
        // Прямая линия (scheme, neon).
        const double ux = dx / length;
        const double uy = dy / length;
        const double startReach = source->reach(ux, uy);
        const double endReach = target->reach(ux, uy);
        if (length <= startReach + endReach) {
            clear();
            return;
        }
        start = QPointF(p1.x() + ux * startReach, p1.y() + uy * startReach);
        tip = QPointF(p2.x() - ux * endReach, p2.y() - uy * endReach);
        const QPointF end = arrow ? QPointF(tip.x() - ux * head * inset, tip.y() - uy * head * inset) : tip;
        path.moveTo(start);
        path.lineTo(end);
        if (mode == QLatin1String("neon") && kind != QLatin1String("group"))
            m_marker = QPointF(start.x() + (tip.x() - start.x()) * 0.55, start.y() + (tip.y() - start.y()) * 0.55);
    }
    m_start = start;
    m_end = tip;
    applyPen();
    setPath(path);
    if (!arrow) {
        m_head->setPolygon(QPolygonF());
        return;
    }
    const QColor color = pen().color();
    m_head->setPolygon(mode == QLatin1String("flat") ? arrowHead(tip, angle, head * 0.8, 0.87, Pi / 6)
                                                       : arrowHead(tip, angle, head));
    m_head->setBrush(color);
    m_head->setPen(Qt::NoPen);
}

void NetworkEdge::refreshTheme()
{
    updatePosition();
}

// --- Сцена ---------------------------------------------------------------------------------

NetworkScene::NetworkScene(QObject *parent) : QGraphicsScene(parent) {}

QString NetworkScene::keyString(const NetworkEdge::Key &key)
{
    return std::get<0>(key) + QLatin1Char('\n') + std::get<1>(key) + QLatin1Char('\n') + std::get<2>(key);
}

void NetworkScene::setNodeStyle(const QString &style)
{
    m_nodeStyle = topologyNodeStyle(style);
    for (NetworkNode *node : std::as_const(nodes))
        node->setDisplayMode(m_nodeStyle);
    // Границы узлов и форма связей изменились: рёбра строятся заново.
    updateEdges();
    emit nodeStyleChanged(m_nodeStyle);
}

void NetworkScene::setEdgeUpdatesSuspended(bool suspended)
{
    m_suspended = suspended;
    if (!suspended)
        updateEdges();
}

void NetworkScene::setEdgeStyle(const QString &style)
{
    m_edgeStyle = style == QLatin1String("plain") ? style : QStringLiteral("ants");
    if (m_antsTimer) {
        m_antsTimer->stop();
        m_antsTimer->deleteLater();
        m_antsTimer = nullptr;
    }
    for (NetworkEdge *edge : std::as_const(edges))
        edge->setStyle(m_edgeStyle);
}

void NetworkScene::ensureAntsTimer()
{
    // Общий таймер «муравьёв» работает, только пока есть подсвеченные рёбра.
    if (m_edgeStyle != QLatin1String("ants") || m_antsTimer)
        return;
    if (std::none_of(edges.begin(), edges.end(), [](NetworkEdge *edge) { return edge->isHighlighted(); }))
        return;
    m_antsTimer = new QTimer(this);
    m_antsTimer->setInterval(NetworkEdge::AntsIntervalMs);
    connect(m_antsTimer, &QTimer::timeout, this, &NetworkScene::advanceAnts);
    m_antsTimer->start();
}

void NetworkScene::advanceAnts()
{
    bool animated = false;
    for (NetworkEdge *edge : std::as_const(edges)) {
        if (edge->isHighlighted()) {
            edge->advanceAnts();
            animated = true;
        }
    }
    if (!animated && m_antsTimer) {
        m_antsTimer->stop();
        m_antsTimer->deleteLater();
        m_antsTimer = nullptr;
    }
}

void NetworkScene::clearGraph()
{
    clear();
    nodes.clear();
    edges.clear();
    edgeIndex.clear();
    incident.clear();
    ownerEdges.clear();
}

NetworkNode *NetworkScene::addNode(const QString &id, const QString &name, const QString &ip, const QString &type,
                                   QPointF position, const QString &iconKey)
{
    if (NetworkNode *existing = nodes.value(id)) {
        existing->updateLabel(name, ip);
        if (!iconKey.isEmpty())
            existing->setIconKey(iconKey);
        return existing;
    }
    auto *node = new NetworkNode(id, name, ip, type, m_nodeStyle, iconKey);
    addItem(node);
    node->setPos(position);
    nodes.insert(id, node);
    return node;
}

NetworkEdge *NetworkScene::addEdge(const QString &sourceId, const QString &targetId, const QString &kind,
                                   const QString &ownerName)
{
    NetworkNode *source = nodes.value(sourceId);
    NetworkNode *target = nodes.value(targetId);
    if (!source || !target || source == target)
        return nullptr;
    const NetworkEdge::Key key{sourceId, targetId, kind};
    const QString keyText = keyString(key);
    const QString owner = ownerName.isEmpty() ? QStringLiteral("group:%1:%2").arg(sourceId, targetId) : ownerName;
    ownerEdges[owner].insert(keyText);
    if (NetworkEdge *existing = edgeIndex.value(keyText)) {
        existing->owners.insert(owner);
        return existing;
    }
    auto *edge = new NetworkEdge(source, target, kind);
    edge->owners = {owner};
    edge->key = key;
    static const QHash<QString, QString> titles = {
        {QStringLiteral("observed"), QStringLiteral("Наблюдаемый переход")},
        {QStringLiteral("unknown"), QStringLiteral("Неизвестное продолжение: число переходов не установлено")},
        {QStringLiteral("hypothesis"), QStringLiteral("Гипотеза общего префикса")},
        {QStringLiteral("group"), QStringLiteral("Принадлежность CIDR-группе, не сетевое соединение")},
    };
    edge->setToolTip(QStringLiteral("%1\n%2 → %3").arg(titles.value(kind, kind), sourceId, targetId));
    edge->setStyle(m_edgeStyle);
    edge->applyPen();
    addItem(edge);
    edges.append(edge);
    edgeIndex.insert(keyText, edge);
    incident[sourceId].insert(edge);
    incident[targetId].insert(edge);
    return edge;
}

NetworkEdge *NetworkScene::edge(const QString &sourceId, const QString &targetId, const QString &kind) const
{
    return edgeIndex.value(keyString({sourceId, targetId, kind}));
}

void NetworkScene::removeOwners(const QStringList &owners)
{
    // Удаляются только связи без оставшихся владельцев.
    QSet<NetworkEdge *> removed;
    for (const QString &owner : owners) {
        const QSet<QString> keys = ownerEdges.take(owner);
        for (const QString &key : keys) {
            NetworkEdge *edge = edgeIndex.value(key);
            if (!edge)
                continue;
            edge->owners.remove(owner);
            if (!edge->owners.isEmpty())
                continue;
            edgeIndex.remove(key);
            incident[std::get<0>(edge->key)].remove(edge);
            incident[std::get<1>(edge->key)].remove(edge);
            removeItem(edge);
            removed.insert(edge);
        }
    }
    if (!removed.isEmpty()) {
        edges.removeIf([&removed](NetworkEdge *edge) { return removed.contains(edge); });
        qDeleteAll(removed);
    }
}

void NetworkScene::removeNodes(const QSet<QString> &ids)
{
    QSet<NetworkEdge *> affected;
    for (const QString &id : ids)
        affected.unite(incident.value(id));
    for (NetworkEdge *edge : std::as_const(affected)) {
        const QString key = keyString(edge->key);
        edgeIndex.remove(key);
        for (const QString &owner : std::as_const(edge->owners))
            ownerEdges[owner].remove(key);
        incident[std::get<0>(edge->key)].remove(edge);
        incident[std::get<1>(edge->key)].remove(edge);
        removeItem(edge);
    }
    edges.removeIf([&affected](NetworkEdge *edge) { return affected.contains(edge); });
    qDeleteAll(affected);
    for (const QString &id : ids) {
        incident.remove(id);
        if (NetworkNode *node = nodes.take(id)) {
            removeItem(node);
            delete node;
        }
    }
}

void NetworkScene::renameNode(const QString &oldId, const QString &newId)
{
    // Смена id группы с переносом индексов связей.
    if (nodes.contains(newId)) {
        removeNodes({oldId});
        return;
    }
    NetworkNode *node = nodes.take(oldId);
    if (!node)
        return;
    node->nodeId = newId;
    // Переименованная группа встаёт в конец порядка, как при новой вставке.
    static quint64 renamed = 1ull << 62;
    node->creationIndex = ++renamed;
    nodes.insert(newId, node);
    const QSet<NetworkEdge *> moved = incident.take(oldId);
    incident[newId].unite(moved);
    for (NetworkEdge *edge : moved) {
        const QString oldKey = keyString(edge->key);
        const QString first = std::get<0>(edge->key) == oldId ? newId : std::get<0>(edge->key);
        const QString second = std::get<1>(edge->key) == oldId ? newId : std::get<1>(edge->key);
        edge->key = {first, second, edge->kind};
        const QString newKey = keyString(edge->key);
        edgeIndex.remove(oldKey);
        edgeIndex.insert(newKey, edge);
        for (const QString &owner : std::as_const(edge->owners)) {
            ownerEdges[owner].remove(oldKey);
            ownerEdges[owner].insert(newKey);
        }
    }
}

void NetworkScene::updateNodeEdges(const QString &id)
{
    for (NetworkEdge *edge : incident.value(id))
        edge->updatePosition();
}

void NetworkScene::updateEdges()
{
    for (NetworkEdge *edge : std::as_const(edges))
        edge->updatePosition();
}

void NetworkScene::clearHighlights()
{
    for (NetworkEdge *edge : std::as_const(edges))
        edge->setHighlighted(false);
    for (NetworkNode *node : std::as_const(nodes))
        node->setHighlighted(false);
}

int NetworkScene::highlightPath(const QStringList &nodeIds, const QList<QPair<QString, QString>> &edgePairs)
{
    for (const QString &id : nodeIds) {
        if (NetworkNode *node = nodes.value(id))
            node->setHighlighted(true);
    }
    int lit = 0;
    for (const auto &[first, second] : edgePairs) {
        NetworkNode *from = nodes.value(first);
        NetworkNode *to = nodes.value(second);
        if (!from || !to || from == to)
            continue;
        for (const QString &kind : {QStringLiteral("observed"), QStringLiteral("unknown"), QStringLiteral("hypothesis"),
                                    QStringLiteral("group")}) {
            if (NetworkEdge *found = edge(first, second, kind)) {
                found->setHighlighted(true);
                ++lit;
                break;
            }
        }
    }
    if (lit)
        ensureAntsTimer();
    return lit;
}

void NetworkScene::refreshTheme()
{
    for (NetworkNode *node : std::as_const(nodes))
        node->refreshTheme();
    // Цвета связей зависят от палитры, а точки связей в режиме иконок - от размеров подписей.
    for (NetworkEdge *edge : std::as_const(edges))
        edge->refreshTheme();
    update();
}

// --- Вид -----------------------------------------------------------------------------------

NetworkView::NetworkView(QWidget *parent) : QGraphicsView(parent)
{
    m_scene = new NetworkScene(this);
    setScene(m_scene);
    setRenderHint(QPainter::Antialiasing);
    setRenderHint(QPainter::TextAntialiasing);
    setDragMode(ScrollHandDrag);
    setTransformationAnchor(AnchorUnderMouse);
    setResizeAnchor(AnchorUnderMouse);
    setFrameShape(QFrame::NoFrame);
    connect(m_scene, &NetworkScene::nodeStyleChanged, this, &NetworkView::applyNodeStyle);
    applyNodeStyle(m_scene->nodeStyle());
}

void NetworkView::applyNodeStyle(const QString &style)
{
    // Виньетка neon привязана к окну, а не к сцене: при прокрутке перерисовывается весь вид.
    setViewportUpdateMode(style == QLatin1String("neon") ? FullViewportUpdate : MinimalViewportUpdate);
    viewport()->update();
}

void NetworkView::drawBackground(QPainter *painter, const QRectF &rect)
{
    const QPalette palette = QApplication::palette();
    const QColor base = palette.color(QPalette::Base);
    const QColor text = palette.color(QPalette::Text);
    const bool dark = darkPalette(palette);
    const QString style = m_scene->nodeStyle();
    if (style == QLatin1String("neon")) {
        // Радиальная виньетка от центра окна: середина чуть подсвечена, края темнее.
        painter->save();
        painter->resetTransform();
        const QRectF area = viewport()->rect();
        QRadialGradient gradient(area.center(), std::max(area.width(), area.height()) * 0.7);
        gradient.setColorAt(0, mixColor(base, topologyAccent(QStringLiteral("network")), dark ? 0.06 : 0.03));
        gradient.setColorAt(1, mixColor(base, Qt::black, dark ? 0.25 : 0.04));
        painter->fillRect(area, gradient);
        painter->restore();
        return;
    }
    const bool lines = style == QLatin1String("flat");
    painter->fillRect(rect, lines ? mixColor(base, text, 0.03) : base);
    // Шаг сетки растёт при отдалении, чтобы она не сливалась.
    const double scaleFactor = std::max(1e-6, transform().m11());
    double step = 24.0;
    while (step * scaleFactor < 14.0)
        step *= 2;
    const double left = std::floor(rect.left() / step) * step;
    const double top = std::floor(rect.top() / step) * step;
    const int columns = int((rect.right() - left) / step) + 1;
    const int rows = int((rect.bottom() - top) / step) + 1;
    if (columns <= 0 || rows <= 0)
        return;
    painter->save();
    if (lines) {
        QPen pen(mixColor(base, text, 0.07), 1);
        pen.setCosmetic(true);
        painter->setPen(pen);
        QList<QLineF> grid;
        grid.reserve(columns + rows);
        for (int column = 0; column < columns; ++column)
            grid.append(QLineF(left + column * step, rect.top(), left + column * step, rect.bottom()));
        for (int row = 0; row < rows; ++row)
            grid.append(QLineF(rect.left(), top + row * step, rect.right(), top + row * step));
        painter->drawLines(grid);
    } else if (qint64(columns) * rows <= 60000) {
        QList<QPointF> points;
        points.reserve(columns * rows);
        for (int row = 0; row < rows; ++row) {
            for (int column = 0; column < columns; ++column)
                points.append(QPointF(left + column * step, top + row * step));
        }
        QPen pen(mixColor(text, base, dark ? 0.8 : 0.84), 1.6);
        pen.setCosmetic(true);
        pen.setCapStyle(Qt::RoundCap);
        painter->setRenderHint(QPainter::Antialiasing, true);
        painter->setPen(pen);
        painter->drawPoints(points.constData(), int(points.size()));
    }
    painter->restore();
}

void NetworkView::mousePressEvent(QMouseEvent *event)
{
    // Alt и перетаскивание по пустому месту - рамка выделения вместо панорамы.
    if (event->button() == Qt::LeftButton && (event->modifiers() & Qt::AltModifier)) {
        m_altBand = true;
        setDragMode(RubberBandDrag);
    }
    QGraphicsView::mousePressEvent(event);
}

void NetworkView::mouseReleaseEvent(QMouseEvent *event)
{
    QGraphicsView::mouseReleaseEvent(event);
    if (m_altBand) {
        m_altBand = false;
        setDragMode(ScrollHandDrag);
    }
}

void NetworkView::keyPressEvent(QKeyEvent *event)
{
    if ((event->key() == Qt::Key_Delete || event->key() == Qt::Key_Backspace) && !event->isAutoRepeat()) {
        const QList<QGraphicsItem *> items = m_scene->items();
        if (std::any_of(items.begin(), items.end(), [](QGraphicsItem *item) { return item->isSelected(); })) {
            emit deleteRequested();
            return;
        }
    }
    QGraphicsView::keyPressEvent(event);
}

void NetworkView::wheelEvent(QWheelEvent *event)
{
    const double factor = event->angleDelta().y() < 0 ? 1 / 1.15 : 1.15;
    scale(factor, factor);
}

void NetworkView::fitView()
{
    const QRectF rect = m_scene->itemsBoundingRect();
    if (rect.isNull())
        return;
    fitInView(rect.adjusted(-60, -60, 60, 60), Qt::KeepAspectRatio);
}

} // namespace dno
