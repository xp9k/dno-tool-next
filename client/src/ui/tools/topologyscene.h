#pragma once

// Граф карты сети: узлы, рёбра со стрелкой у цели (наблюдаемый переход, неизвестный участок,
// гипотеза, принадлежность CIDR), сцена с индексами связей по владельцам и вид с масштабом
// колесом и рамкой по Alt. Стиль отображения (topology_node_style) задаёт вид узлов, форму
// связей и фон: scheme - карточки, прямые линии, сетка точек; icons - круги с подписью,
// плавные кривые; neon - светящиеся капсулы, линии цветами концов; flat - плоские блоки,
// прямоугольные соединители, сетка линий.

#include <QGraphicsPathItem>
#include <QGraphicsRectItem>
#include <QGraphicsScene>
#include <QGraphicsView>
#include <QHash>
#include <QPixmap>
#include <QPointer>
#include <QSet>
#include <QStringList>

#include <memory>
#include <optional>
#include <tuple>

class QGraphicsPolygonItem;
class QSvgRenderer;
class QTimer;

namespace dno {

class NetworkScene;

QColor topologyAccent(const QString &nodeType);
QColor topologyHighlight();
// Стиль отображения: scheme, icons, neon, flat; неизвестное значение - scheme.
QString topologyNodeStyle(const QString &style);
// Значок типа узла для легенды (круг акцентного цвета с иконкой) и образец линии связи в стиле.
QPixmap topologyBadge(const QString &nodeType, int size, qreal devicePixelRatio);
QPixmap topologyEdgeSample(const QString &kind, const QString &style, QSize size, qreal devicePixelRatio);

class NetworkNode : public QGraphicsRectItem
{
public:
    // Карточка (scheme).
    static constexpr double Width = 160;
    static constexpr double Height = 52;
    static constexpr double CardRadius = 10;
    static constexpr double CardPad = 8;
    static constexpr double BadgeSize = 30;
    static constexpr double BadgeGlyph = 18;
    // Круг с подписью (icons).
    static constexpr double IconSize = 48;
    static constexpr double IconGlyph = 30;
    static constexpr double IconGap = 6;
    static constexpr double LabelPad = 8;
    static constexpr double IconMaxWidth = 220;
    // Капсула (neon) и плоский блок (flat).
    static constexpr double PillWidth = 156;
    static constexpr double PillHeight = 42;
    static constexpr double FlatWidth = 148;
    static constexpr double FlatHeight = 46;

    NetworkNode(const QString &id, const QString &name, const QString &ip, const QString &type,
                const QString &displayMode = QStringLiteral("scheme"), const QString &iconKey = QString());

    QString nodeId;
    QString name;
    QString ip;
    QString nodeType;
    // Порядок появления на сцене: раскладка и поиск идут по нему.
    quint64 creationIndex = 0;

    void updateLabel(const std::optional<QString> &newName, const std::optional<QString> &newIp = std::nullopt);
    void setDisplayMode(const QString &mode, const QString &iconKey = QString());
    QString displayMode() const { return m_displayMode; }
    void setIconKey(const QString &iconKey);
    QString iconKey() const { return m_iconKey; }
    void refreshTheme();
    void setHighlighted(bool on);
    bool isHighlighted() const { return m_highlighted; }
    QPointF halfSize() const;
    // Точка сцены, к которой сходятся связи, и расстояние от неё до края узла по направлению.
    QPointF anchorPoint() const;
    double reach(double ux, double uy) const;
    QRectF boundingRect() const override;

protected:
    void paint(QPainter *painter, const QStyleOptionGraphicsItem *option, QWidget *widget) override;
    QVariant itemChange(GraphicsItemChange change, const QVariant &value) override;
    void hoverEnterEvent(QGraphicsSceneHoverEvent *event) override;
    void hoverLeaveEvent(QGraphicsSceneHoverEvent *event) override;
    void mousePressEvent(QGraphicsSceneMouseEvent *event) override;
    void mouseMoveEvent(QGraphicsSceneMouseEvent *event) override;
    void mouseReleaseEvent(QGraphicsSceneMouseEvent *event) override;

private:
    friend class NetworkScene;
    NetworkScene *networkScene() const;
    void updateGeometryForMode();
    void paintLabels(QPainter *painter, const QRectF &area, Qt::Alignment align) const;
    void paintCard(QPainter *painter) const;
    void paintIcon(QPainter *painter) const;
    void paintNeon(QPainter *painter) const;
    void paintFlat(QPainter *painter) const;

    QString m_displayMode;
    QString m_iconKey;
    QSvgRenderer *m_iconRenderer = nullptr;
    std::optional<QRectF> m_iconRect;
    std::optional<QRectF> m_labelRect;
    bool m_highlighted = false;
    bool m_hovered = false;
    std::optional<QPointF> m_dragStart;
    QList<NetworkNode *> m_altFollowers;
};

class NetworkEdge : public QGraphicsPathItem
{
public:
    static constexpr double ArrowSize = 10;
    static constexpr double Dash = 8;
    static constexpr double Gap = 10;
    static constexpr int AntsIntervalMs = 70;
    static constexpr double AntsStep = 4;

    using Key = std::tuple<QString, QString, QString>;  // источник, цель, вид

    NetworkEdge(NetworkNode *source, NetworkNode *target, const QString &kind);

    NetworkNode *source;
    NetworkNode *target;
    QString kind;
    QSet<QString> owners;
    Key key;

    void setStyle(const QString &style);
    QString style() const { return m_style; }
    void advanceAnts();
    void setHighlighted(bool on);
    bool isHighlighted() const { return m_highlighted; }
    void applyPen();
    void updatePosition();
    void refreshTheme();
    QRectF boundingRect() const override;
    QPainterPath shape() const override;

protected:
    void paint(QPainter *painter, const QStyleOptionGraphicsItem *option, QWidget *widget) override;

private:
    QString displayMode() const;

    QString m_style = QStringLiteral("ants");
    double m_phase = 0;
    bool m_highlighted = false;
    // Концы линии (для градиента neon) и маркер направления на середине.
    QPointF m_start;
    QPointF m_end;
    std::optional<QPointF> m_marker;
    QGraphicsPolygonItem *m_head;
};

class NetworkScene : public QGraphicsScene
{
    Q_OBJECT

public:
    explicit NetworkScene(QObject *parent = nullptr);

    QHash<QString, NetworkNode *> nodes;
    QList<NetworkEdge *> edges;
    QHash<QString, NetworkEdge *> edgeIndex;            // ключ ребра строкой
    QHash<QString, QSet<NetworkEdge *>> incident;       // узел -> рёбра
    QHash<QString, QSet<QString>> ownerEdges;           // владелец -> ключи рёбер

    static QString keyString(const NetworkEdge::Key &key);
    void setNodeStyle(const QString &style);
    QString nodeStyle() const { return m_nodeStyle; }
    void setEdgeUpdatesSuspended(bool suspended);
    bool edgeUpdatesSuspended() const { return m_suspended; }
    void setEdgeStyle(const QString &style);
    QString edgeStyle() const { return m_edgeStyle; }
    void clearGraph();
    NetworkNode *addNode(const QString &id, const QString &name, const QString &ip, const QString &type,
                         QPointF position = {}, const QString &iconKey = QString());
    NetworkEdge *addEdge(const QString &sourceId, const QString &targetId, const QString &kind = QStringLiteral("group"),
                         const QString &owner = QString());
    NetworkEdge *edge(const QString &sourceId, const QString &targetId, const QString &kind) const;
    void removeOwners(const QStringList &owners);
    void removeNodes(const QSet<QString> &ids);
    void renameNode(const QString &oldId, const QString &newId);
    void updateNodeEdges(const QString &id);
    void updateEdges();
    void clearHighlights();
    int highlightPath(const QStringList &nodeIds, const QList<QPair<QString, QString>> &edgePairs);
    void refreshTheme();

signals:
    void nodeStyleChanged(const QString &style);

private:
    void ensureAntsTimer();
    void advanceAnts();

    bool m_suspended = false;
    QString m_edgeStyle = QStringLiteral("ants");
    QString m_nodeStyle = QStringLiteral("scheme");
    QTimer *m_antsTimer = nullptr;
};

class NetworkView : public QGraphicsView
{
    Q_OBJECT

public:
    explicit NetworkView(QWidget *parent = nullptr);
    NetworkScene *networkScene() const { return m_scene; }
    void fitView();

signals:
    // Delete на выделенном: что удалять, решает окно (с подтверждением).
    void deleteRequested();

protected:
    void mousePressEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;
    void wheelEvent(QWheelEvent *event) override;
    void drawBackground(QPainter *painter, const QRectF &rect) override;

private:
    void applyNodeStyle(const QString &style);

    NetworkScene *m_scene;
    bool m_altBand = false;
};

} // namespace dno
