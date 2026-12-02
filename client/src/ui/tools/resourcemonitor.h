#pragma once

// «Мониторинг ресурсов»: плитки ресурсов (общий кэш, реестр сеансов, VNC, Veyon WebAPI),
// пулы и задачи ядра, выдвижная панель подробностей. Данные - снимок ядра `GET /monitor`
// раз в секунду; сведения о процессе Veyon ядро обновляет раз в 5 секунд.

#include <QFrame>
#include <QHash>
#include <QJsonObject>
#include <QStringList>
#include <QWidget>

#include <optional>

class QGridLayout;
class QLabel;
class QProgressBar;
class QPushButton;
class QSizeGrip;
class QStackedLayout;
class QTabWidget;
class QTableWidget;
class QTimer;
class QToolButton;

namespace dno {

class CoreConnection;

// Краткая загрузка ресурса; щелчок и клавиатура открывают подробности.
class ResourceTile : public QFrame
{
    Q_OBJECT

public:
    ResourceTile(const QString &key, const QString &title, QWidget *parent = nullptr);
    void updateUsage(const QString &value, const QString &limit, const QString &secondary, std::optional<double> ratio,
                     const QString &state, bool warning, bool selected);
    void setCompact(bool compact);
    QString key() const { return m_key; }
    QString valueText() const;

signals:
    void activated(const QString &key);

protected:
    void mousePressEvent(QMouseEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;

private:
    QString m_key;
    bool m_compact = false;
    QPair<QString, QString> m_primary{QStringLiteral("нет данных"), QStringLiteral("нет данных")};
    QLabel *m_title;
    QLabel *m_status;
    QLabel *m_value;
    QLabel *m_limit;
    QProgressBar *m_bar;
    QLabel *m_secondary;
};

class ResourceMonitorDialog : public QWidget
{
    Q_OBJECT

public:
    explicit ResourceMonitorDialog(CoreConnection *connection, QWidget *parent = nullptr);

    // Применить снимок ядра (открыто для тестов).
    void applySnapshot(const QJsonObject &snapshot);
    bool isLoaded() const { return m_loaded; }
    QTableWidget *poolTable() const { return m_poolTable; }
    QTableWidget *tasksTable() const { return m_tasks; }
    QTableWidget *metricsTable() const { return m_detailMetrics; }
    QLabel *poolSummary() const { return m_poolSummary; }
    QLabel *warningBanner() const { return m_warningBanner; }
    QLabel *detailsTitle() const { return m_detailsTitle; }
    QPushButton *veyonRestartButton() const { return m_veyonRestart; }
    ResourceTile *tile(const QString &key) const { return m_tiles.value(key); }
    bool isDrawerOpen() const;
    void selectResource(const QString &key);
    void selectPool(const QString &key);
    void closeDrawer();

signals:
    void loaded();

protected:
    void resizeEvent(QResizeEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;
    bool eventFilter(QObject *watched, QEvent *event) override;
    void closeEvent(QCloseEvent *event) override;

private:
    struct Resource {
        QString title;
        QList<QPair<QString, QString>> details;
        QString scope;
    };
    struct Row {
        QString key;
        QStringList values;
        bool warning = false;
    };

    void setupUi();
    QTableWidget *makeTable(const QStringList &headers);
    void refresh();
    void arrangeTiles();
    void positionSizeGrip();
    void applyDrawerWidth();
    void resizeDrawer(int delta);
    void toggleDrawerExpanded();
    void updateDrawerExpandButton();
    void openDrawer();
    void syncTable(QTableWidget *table, const QList<Row> &rows);
    void renderPools();
    void renderResources();
    void renderDetails();
    void restartVeyon();
    void fitTaskWidth();

    CoreConnection *m_connection;
    bool m_loaded = false;
    bool m_inFlight = false;
    QJsonObject m_snapshot;
    QHash<QString, Resource> m_resources;
    QHash<QString, QJsonObject> m_pools;
    std::optional<QPair<QString, QString>> m_selected;  // ("resource" | "pool", ключ)
    QStringList m_tileOrder;
    int m_drawerWidth = 440;
    bool m_drawerExpanded = false;
    int m_taskWidth = 150;
    bool m_adjustingTaskWidth = false;

    QTimer *m_timer;
    QStackedLayout *m_stack;
    QGridLayout *m_tilesLayout;
    QHash<QString, ResourceTile *> m_tiles;
    QStringList m_tileKeys;
    QLabel *m_warningBanner;
    QLabel *m_poolSummary;
    QTableWidget *m_poolTable;
    QWidget *m_drawerLayer;
    QFrame *m_detailsBody;
    QWidget *m_drawerHandle;
    QLabel *m_detailsTitle;
    QToolButton *m_drawerExpand;
    QToolButton *m_drawerClose;
    QLabel *m_detailsScope;
    QWidget *m_poolDetails;
    QLabel *m_poolLoad;
    QProgressBar *m_poolLoadBar;
    QLabel *m_poolQueue;
    QTableWidget *m_poolSources;
    QTabWidget *m_detailTabs;
    QTableWidget *m_detailMetrics;
    QTableWidget *m_tasks = nullptr;  // фильтр событий панели срабатывает до создания таблицы
    QWidget *m_tasksPage;
    QLabel *m_tasksEmpty;
    QPushButton *m_veyonRestart;
    QSizeGrip *m_sizeGrip;
};

} // namespace dno
