#include "ui/tools/topologyscene.h"
#include "ui/common/icons.h"

#include <QApplication>
#include <QGraphicsPolygonItem>
#include <QGraphicsSceneMouseEvent>
#include <QGraphicsTextItem>
#include <QKeyEvent>
#include <QPainter>
#include <QPalette>
#include <QSvgRenderer>
#include <QTimer>
#include <QWheelEvent>

#include <cmath>
#include <memory>

namespace dno {

namespace {

QColor nodeBrush(const QString &type)
{
    // Фон узла: базовый цвет палитры, тонированный под тип (4:1), читается в любой теме.
    const QColor base = QApplication::palette().color(QPalette::Base);
    const QColor tint = topologyAccent(type);
    return QColor((base.red() * 4 + tint.red()) / 5, (base.green() * 4 + tint.green()) / 5,
                  (base.blue() * 4 + tint.blue()) / 5);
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

} // namespace

QColor topologyAccent(const QString &nodeType)
{
    // Акцентные цвета типов узлов одинаковы в обеих темах, фон - из палитры.
    static const QHash<QString, QString> colors = {
        {QStringLiteral("network"), QStringLiteral("#4f9cff")}, {QStringLiteral("router"), QStringLiteral("#ffb74d")},
        {QStringLiteral("host"), QStringLiteral("#55d98b")},    {QStringLiteral("local"), QStringLiteral("#b388ff")},
        {QStringLiteral("unknown"), QStringLiteral("#8a93a3")},
    };
    return QColor(colors.value(nodeType, QStringLiteral("#aaaaaa")));
}

QColor topologyHighlight()
{
    return QApplication::palette().color(QPalette::Highlight);
}

// --- Узел ----------------------------------------------------------------------------------

NetworkNode::NetworkNode(const QString &id, const QString &nodeName, const QString &nodeIp, const QString &type,
                         const QString &displayMode, const QString &key)
    : QGraphicsRectItem(-Width / 2, -Height / 2, Width, Height), nodeId(id), name(nodeName), ip(nodeIp), nodeType(type),
      m_displayMode(displayMode == QLatin1String("icons") ? QStringLiteral("icons") : QStringLiteral("scheme")),
      m_iconKey(key.isEmpty() ? defaultIconKey(type) : key)
{
    static quint64 counter = 0;
    creationIndex = ++counter;
    setFlags(ItemIsMovable | ItemIsSelectable | ItemSendsGeometryChanges);
    setAcceptHoverEvents(true);
    m_nameItem = new QGraphicsTextItem(this);
    m_nameItem->setPlainText(name);
    QFont nameFont;
    nameFont.setPointSize(9);
    nameFont.setBold(true);
    m_nameItem->setFont(nameFont);
    m_nameItem->setZValue(100);
    m_ipItem = new QGraphicsTextItem(this);
    m_ipItem->setPlainText(ip);
    QFont ipFont;
    ipFont.setPointSize(8);
    m_ipItem->setFont(ipFont);
    m_ipItem->setZValue(100);
    refreshTheme();
}

NetworkScene *NetworkNode::networkScene() const
{
    return qobject_cast<NetworkScene *>(scene());
}

void NetworkNode::refreshTextColors()
{
    const QPalette palette = QApplication::palette();
    m_nameItem->setDefaultTextColor(palette.color(QPalette::Text));
    m_ipItem->setDefaultTextColor(palette.color(QPalette::PlaceholderText));
}

QPointF NetworkNode::halfSize() const
{
    return {rect().width() / 2, rect().height() / 2};
}

void NetworkNode::updateTextPosition()
{
    if (m_displayMode != QLatin1String("icons")) {
        setRect(-Width / 2, -Height / 2, Width, Height);
        m_nameItem->setPos(-m_nameItem->boundingRect().width() / 2, -23);
        m_ipItem->setPos(-m_ipItem->boundingRect().width() / 2, 2);
        m_iconRect.reset();
        return;
    }
    // Иконка сверху по центру, подписи снизу; rect покрывает иконку и подписи, чтобы
    // клики работали и стрелки упирались в край подписи.
    const QRectF nameRect = m_nameItem->boundingRect();
    const QRectF ipRect = m_ipItem->boundingRect();
    const double totalWidth = std::min(std::max({IconSize, nameRect.width(), ipRect.width()}) + IconPad * 2, IconMaxWidth);
    const double totalHeight = IconSize + IconGap + nameRect.height() + ipRect.height() + IconPad * 2;
    setRect(-totalWidth / 2, -totalHeight / 2, totalWidth, totalHeight);
    const double top = -totalHeight / 2 + IconPad;
    m_iconRect = QRectF(-IconSize / 2, top, IconSize, IconSize);
    const double nameY = top + IconSize + IconGap;
    m_nameItem->setPos(-nameRect.width() / 2, nameY);
    m_ipItem->setPos(-ipRect.width() / 2, nameY + nameRect.height());
}

void NetworkNode::updateLabel(const std::optional<QString> &newName, const std::optional<QString> &newIp)
{
    if (newName)
        name = *newName;
    if (newIp)
        ip = *newIp;
    m_nameItem->setPlainText(name);
    m_ipItem->setPlainText(ip);
    updateTextPosition();
    // В режиме иконок бокс мог вырасти под длинную подпись: рёбра подрезаются заново.
    if (m_displayMode == QLatin1String("icons")) {
        if (NetworkScene *owner = networkScene(); owner && !owner->edgeUpdatesSuspended())
            owner->updateNodeEdges(nodeId);
    }
}

void NetworkNode::setDisplayMode(const QString &mode, const QString &key)
{
    m_displayMode = mode == QLatin1String("icons") ? QStringLiteral("icons") : QStringLiteral("scheme");
    if (!key.isEmpty())
        m_iconKey = key;
    refreshTheme();
    update();
}

void NetworkNode::setIconKey(const QString &key)
{
    if (!key.isEmpty())
        m_iconKey = key;
    if (m_displayMode == QLatin1String("icons")) {
        m_iconRenderer = iconRenderer(m_iconKey);
        update();
    }
}

void NetworkNode::refreshTheme()
{
    // В режиме иконок рамки нет: она рисуется в paint только у выделенных и подсвеченных.
    const QColor accent = topologyAccent(nodeType);
    if (m_displayMode == QLatin1String("icons")) {
        setBrush(Qt::NoBrush);
        setPen(Qt::NoPen);
        m_iconRenderer = iconRenderer(m_iconKey);
    } else {
        setBrush(nodeBrush(nodeType));
        setPen(QPen(accent, m_highlighted ? 4 : 2));
    }
    refreshTextColors();
    updateTextPosition();
}

void NetworkNode::paint(QPainter *painter, const QStyleOptionGraphicsItem *option, QWidget *widget)
{
    if (m_displayMode != QLatin1String("icons")) {
        QGraphicsRectItem::paint(painter, option, widget);
        return;
    }
    if (m_highlighted || isSelected()) {
        painter->save();
        painter->setRenderHint(QPainter::Antialiasing, true);
        painter->setBrush(Qt::NoBrush);
        painter->setPen(QPen(m_highlighted ? topologyHighlight() : topologyAccent(nodeType), m_highlighted ? 3.0 : 2.0));
        painter->drawRoundedRect(rect(), 8.0, 8.0);
        painter->restore();
    }
    if (!m_iconRenderer)
        return;
    painter->save();
    painter->setRenderHint(QPainter::Antialiasing, true);
    m_iconRenderer->render(painter, m_iconRect.value_or(QRectF(-IconSize / 2, -IconSize / 2, IconSize, IconSize)));
    painter->restore();
}

void NetworkNode::setHighlighted(bool on)
{
    m_highlighted = on;
    refreshTheme();
    update();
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
    m_mid = QApplication::palette().color(QPalette::Mid);
    m_highlightColor = topologyHighlight();
    // Наконечник - отдельный элемент: линия может быть пунктирной, стрелка всегда сплошная.
    m_head = new QGraphicsPolygonItem(this);
    m_head->setZValue(0);
    setPen(QPen(m_mid, 1.2));
    setBrush(Qt::NoBrush);
    setZValue(-10);
    updatePosition();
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
    QPen pen(m_highlighted ? m_highlightColor : m_mid, m_highlighted ? 2.5 : 1.2);
    pen.setCapStyle(Qt::FlatCap);
    if (kind == QLatin1String("group")) {
        pen.setStyle(Qt::DotLine);
    } else if (kind == QLatin1String("unknown")) {
        pen.setStyle(Qt::DashLine);
    } else if (kind == QLatin1String("hypothesis")) {
        pen.setStyle(Qt::DashDotLine);
    } else if (m_style == QLatin1String("ants") && m_highlighted) {
        // Отрицательный сдвиг пунктира ведёт штрихи к цели.
        pen.setDashPattern({Dash, Gap});
        pen.setDashOffset(-std::fmod(m_phase, Dash + Gap));
    }
    setPen(pen);
    setBrush(Qt::NoBrush);
}

void NetworkEdge::updatePosition()
{
    // Линия и стрелка подрезаются к границам узлов: иначе наконечник прячется под узлом.
    const QPointF p1 = source->scenePos();
    const QPointF p2 = target->scenePos();
    const double dx = p2.x() - p1.x();
    const double dy = p2.y() - p1.y();
    const double length = std::hypot(dx, dy);
    QPainterPath path;
    if (length < 1e-6) {
        setPath(path);
        m_head->setPolygon(QPolygonF());
        return;
    }
    const double ux = dx / length;
    const double uy = dy / length;
    const double angle = std::atan2(dy, dx);
    const double spread = 3.14159265358979323846 / 7.0;
    auto boundary = [ux, uy](QPointF center, double sign, NetworkNode *node) {
        const QPointF half = node->halfSize() + QPointF(3, 3);
        const double ax = std::abs(ux);
        const double ay = std::abs(uy);
        const double t = ax < 1e-9 ? half.y() : ay < 1e-9 ? half.x() : std::min(half.x() / ax, half.y() / ay);
        return QPointF(center.x() + ux * t * sign, center.y() + uy * t * sign);
    };
    const QPointF start = boundary(p1, 1.0, source);
    const QPointF tip = boundary(p2, -1.0, target);
    const QPointF backLeft(tip.x() - std::cos(angle - spread) * ArrowSize, tip.y() - std::sin(angle - spread) * ArrowSize);
    const QPointF backRight(tip.x() - std::cos(angle + spread) * ArrowSize, tip.y() - std::sin(angle + spread) * ArrowSize);
    // Линия - до середины основания наконечника, чтобы стрелка не смещалась вбок.
    const QPointF baseMid(tip.x() - std::cos(angle) * ArrowSize * std::cos(spread),
                          tip.y() - std::sin(angle) * ArrowSize * std::cos(spread));
    path.moveTo(start);
    path.lineTo(baseMid);
    applyPen();
    setPath(path);
    const QColor color = m_highlighted ? m_highlightColor : m_mid;
    m_head->setPolygon(QPolygonF({tip, backLeft, backRight}));
    m_head->setBrush(color);
    m_head->setPen(QPen(color, 1.0));
}

// --- Сцена ---------------------------------------------------------------------------------

NetworkScene::NetworkScene(QObject *parent) : QGraphicsScene(parent) {}

QString NetworkScene::keyString(const NetworkEdge::Key &key)
{
    return std::get<0>(key) + QLatin1Char('\n') + std::get<1>(key) + QLatin1Char('\n') + std::get<2>(key);
}

void NetworkScene::setNodeStyle(const QString &style)
{
    m_nodeStyle = style == QLatin1String("icons") ? QStringLiteral("icons") : QStringLiteral("scheme");
    for (NetworkNode *node : std::as_const(nodes))
        node->setDisplayMode(m_nodeStyle);
    // Границы узлов изменились: рёбра подрезаются к новым боксам.
    updateEdges();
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
