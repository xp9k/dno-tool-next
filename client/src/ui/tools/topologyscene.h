#pragma once

// Граф карты сети: узлы (схема - цветной прямоугольник, иконки - значок topo_* с подписью),
// рёбра со стрелкой у цели (наблюдаемый переход, неизвестный участок, гипотеза, принадлежность
// CIDR), сцена с индексами связей по владельцам и вид с масштабом колесом и рамкой по Alt.

#include <QGraphicsPathItem>
#include <QGraphicsRectItem>
#include <QGraphicsScene>
#include <QGraphicsView>
#include <QHash>
#include <QPointer>
#include <QSet>
#include <QStringList>

#include <memory>
#include <optional>
#include <tuple>

class QGraphicsPolygonItem;
class QGraphicsTextItem;
class QSvgRenderer;
class QTimer;

namespace dno {

class NetworkScene;

QColor topologyAccent(const QString &nodeType);
QColor topologyHighlight();

class NetworkNode : public QGraphicsRectItem
{
public:
    static constexpr double Width = 160;
    static constexpr double Height = 54;
    static constexpr double IconSize = 48;
    static constexpr double IconPad = 8;
    static constexpr double IconGap = 4;
    static constexpr double IconMaxWidth = 240;

    NetworkNode(const QString &id, const QString &name, const QString &ip, const QString &type,
                const QString &displayMode = QStringLiteral("scheme"), const QString &iconKey = QString());

    QString nodeId;
    QString name;
    QString ip;
    QString nodeType;
    // Порядок появления на сцене: раскладка и поиск идут по нему.
    quint64 creationIndex = 0;
    // Позиция до визуального объединения неизвестных узлов.
    std::optional<QPointF> ungroupedPosition;

    void updateLabel(const std::optional<QString> &newName, const std::optional<QString> &newIp = std::nullopt);
    void setDisplayMode(const QString &mode, const QString &iconKey = QString());
    void setIconKey(const QString &iconKey);
    QString iconKey() const { return m_iconKey; }
    void refreshTheme();
    void setHighlighted(bool on);
    bool isHighlighted() const { return m_highlighted; }
    QPointF halfSize() const;
    QGraphicsTextItem *nameItem() const { return m_nameItem; }

protected:
    void paint(QPainter *painter, const QStyleOptionGraphicsItem *option, QWidget *widget) override;
    QVariant itemChange(GraphicsItemChange change, const QVariant &value) override;
    void mousePressEvent(QGraphicsSceneMouseEvent *event) override;
    void mouseMoveEvent(QGraphicsSceneMouseEvent *event) override;
    void mouseReleaseEvent(QGraphicsSceneMouseEvent *event) override;

private:
    friend class NetworkScene;
    NetworkScene *networkScene() const;
    void refreshTextColors();
    void updateTextPosition();

    QString m_displayMode;
    QString m_iconKey;
    QSvgRenderer *m_iconRenderer = nullptr;
    std::optional<QRectF> m_iconRect;
    bool m_highlighted = false;
    std::optional<QPointF> m_dragStart;
    QList<NetworkNode *> m_altFollowers;
    QGraphicsTextItem *m_nameItem;
    QGraphicsTextItem *m_ipItem;
};

class NetworkEdge : public QGraphicsPathItem
{
public:
    static constexpr double ArrowSize = 12;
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

private:
    QColor m_mid;
    QColor m_highlightColor;
    QString m_style = QStringLiteral("ants");
    double m_phase = 0;
    bool m_highlighted = false;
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

private:
    NetworkScene *m_scene;
    bool m_altBand = false;
};

} // namespace dno
