#pragma once

// «Карта сети»: пинг-развёртка подсетей, трассировки и граф топологии. Скан и трассировку
// ведёт ядро (`/topology/scans`, `/topology/traces`, события `topology.batch` и
// `topology.trace`); настройки - `network.topology_*` (`/topology/settings`).
// Окно одно на главное окно и при закрытии только прячется: карта живёт до выхода.

#include <QDialog>
#include <QElapsedTimer>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QSet>
#include <QStringList>

#include <optional>

class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QProgressBar;
class QPushButton;
class QSlider;
class QSpinBox;
class QSplitter;
class QTimer;

namespace dno {

class CoreConnection;
class NetworkNode;
class NetworkView;
class ThreadCountSlider;

// Вписать подсеть в список CIDR, заменив поглощённые строки; (текст, изменился ли).
QPair<QString, bool> updateSubnetsText(const QString &text, const QString &network);
// Уникальные IPv4-подсети из списка (по строке), без перечисления адресов.
QStringList parseNetworks(const QString &text);

class TopologyMapDialog : public QDialog
{
    Q_OBJECT

public:
    explicit TopologyMapDialog(CoreConnection *connection, QWidget *parent = nullptr);

    void handleEvent(const QString &type, const QJsonObject &data);
    void refreshIcons();
    bool isLoaded() const { return m_loaded; }
    bool isRunning() const { return m_running; }
    NetworkView *view() const { return m_view; }
    QPlainTextEdit *subnetsEdit() const { return m_subnets; }
    QPlainTextEdit *infoEdit() const { return m_info; }
    QPushButton *scanButton() const { return m_scanButton; }
    QPushButton *stopButton() const { return m_stopButton; }
    QPushButton *retraceButton() const { return m_retraceButton; }
    QLabel *statusLabel() const { return m_status; }
    QLabel *foundLabel() const { return m_foundLabel; }
    QComboBox *nodeStyleCombo() const { return m_nodeStyleCombo; }
    QLineEdit *searchEdit() const { return m_search; }
    void startScan();
    void stopScan();
    void clearGraph();
    void resetMap();
    void findNode();
    void retraceSelectedHost();
    bool rescanSubnet(const QString &network);
    void deleteNodes(QList<NetworkNode *> nodes, bool confirm = true);

signals:
    void loaded();
    void scanFinished();
    void traceFinished();

protected:
    void closeEvent(QCloseEvent *event) override;

private:
    struct PersistQueue {
        bool inFlight = false;
        std::optional<QJsonObject> next;
    };

    void buildUi();
    void loadSettings(const QJsonObject &settings);
    void persistSettings();
    void sendPersist(const QJsonObject &body);
    QList<int> tcpPortValues(QString *error) const;
    QString nodeStyle() const;
    void updateLegend();
    void updateSpreadLabel();
    void layoutOptionChanged();
    void setInputsEnabled(bool enabled);
    void setupRunState();
    bool startEngine(const QStringList &networks, const QStringList &known);
    void invalidateJobs();

    // Данные узлов.
    QJsonObject device(const QString &ip) const;
    struct Presentation {
        QString name;
        QString iconKey;
        QString type;
        QString reason;
    };
    Presentation devicePresentation(const QString &ip, const QString &role) const;
    void refreshDeviceNode(const QString &ip);
    void setNodeName(NetworkNode *node, const QString &name);
    QString savedNameFor(const QString &id, const QString &fallback) const;
    static QString hopNodeId(const QString &destination, const QJsonObject &hop, int index);
    QStringList chainIds(const QString &destination, const QJsonArray &hops) const;
    void rebuildUnknownNodes();
    // Молчащие хопы, неотличимые по положению: ключ - ближайший ответивший предшественник и номер хопа.
    QString unknownGroupKey(NetworkNode *node) const;
    QHash<QString, QList<NetworkNode *>> unknownGroups() const;

    // События скана.
    void applyItem(const QJsonObject &item);
    void onProbe(const QJsonObject &item);
    void onName(const QString &ip, const QString &name, const QJsonObject &dev);
    void onDevice(const QString &ip, const QJsonObject &dev);
    void onHostFound(const QString &network, const QString &ip, QString hostname);
    void onRouteFound(const QString &network, const QString &representative, QJsonObject route, bool shared);
    void applyPersonalRoute(const QString &destination, QJsonObject route, const QString &network = QString());
    void linkChain(const QString &host, const QStringList &chain, const QString &src);
    void linkRouteEdges(const QString &destination);
    void ensureLocal(const QString &src);
    QStringList ensureRouteNodes(const QString &owner, const QJsonArray &hops);
    void onScanFinished();
    void onTrace(const QJsonObject &data);
    void updateProgress(int current, int total);
    void renderStatus(const std::optional<QString> &text = std::nullopt);
    void tickClock();
    double elapsedSeconds() const;

    // Граф.
    void layoutGraph();
    void fitView();
    void showGraphMenu(const QPoint &pos);
    void nodeProperties(NetworkNode *node);
    void deleteSelected();
    void removeDataNodes(const QSet<QString> &removed);
    std::tuple<QStringList, QString, QStringList> chainForHost(const QString &ip) const;
    QStringList routePrefixTo(const QString &routerIp) const;
    int highlightPathTo(NetworkNode *node);
    void refreshRetraceButton();
    void nodeSelected();
    QList<NetworkNode *> selectedNodes() const;

    CoreConnection *m_connection;
    bool m_loaded = false;
    bool m_closed = false;
    bool m_running = false;
    bool m_stopRequested = false;
    int m_generation = 0;
    int m_scanGeneration = -1;
    QString m_scanId;
    QString m_traceId;
    int m_traceGeneration = -1;
    QString m_scanError;
    QString m_rescanNetwork;
    std::shared_ptr<PersistQueue> m_persist = std::make_shared<PersistQueue>();

    QHash<QString, QJsonArray> m_probes;          // ip -> пробы живого узла
    QHash<QString, QJsonObject> m_devices;        // ip -> тип и признаки от ядра
    QHash<QString, QJsonObject> m_bareDevices;    // ip -> тип только по имени (признаков нет)
    QHash<QString, QString> m_hostNetwork;        // хост -> подсеть
    QHash<QString, QString> m_hostnames;
    QHash<QString, QJsonObject> m_routes;         // персональные маршруты: хост -> измерение
    QHash<QString, QJsonObject> m_networkRoutes;  // подсеть -> {representative, prefix, hops, src, result}
    QHash<QString, QString> m_routeSource;        // назначение -> адрес этого компьютера
    QHash<QString, QString> m_nodeNames;          // сохранённые подписи узлов
    QHash<QString, QString> m_unknownShownAs;     // скрытый молчащий хоп -> видимый узел его группы
    QSet<QString> m_checkedHosts;                 // адреса, проверенные текущим сканом
    QSet<QString> m_foundHosts;
    int m_planChecked = 0;
    int m_planAvailable = 0;

    QString m_phase = QStringLiteral("idle");
    int m_phaseDone = 0;
    int m_phaseTotal = 0;
    int m_routesDone = 0;
    int m_routesTotal = 0;
    bool m_started = false;
    QElapsedTimer m_startedAt;
    QTimer *m_clock;

    QPushButton *m_scanButton;
    QPushButton *m_stopButton;
    QWidget *m_paramsBody;
    QSplitter *m_mainSplitter;
    QPlainTextEdit *m_subnets;
    ThreadCountSlider *m_threads;
    QComboBox *m_discoveryMode;
    QLineEdit *m_tcpPorts;
    ThreadCountSlider *m_traceThreads;
    QSpinBox *m_maxHops;
    QSpinBox *m_traceTimeout;
    QSpinBox *m_traceRetries;
    QCheckBox *m_scanFound;
    QCheckBox *m_exactRoutes;
    QCheckBox *m_mergeUnknown;
    QComboBox *m_layoutCombo;
    QComboBox *m_edgeStyleCombo;
    QComboBox *m_nodeStyleCombo;
    QSlider *m_spreadSlider;
    QLabel *m_spreadLabel;
    NetworkView *m_view;
    QPlainTextEdit *m_info;
    QPushButton *m_retraceButton;
    QLineEdit *m_search;
    QPushButton *m_fitButton;
    QPushButton *m_resetButton;
    QPushButton *m_clearButton;
    QList<QLabel *> m_legendLabels;
    QLabel *m_phaseLabel;
    QLabel *m_checkedLabel;
    QLabel *m_foundLabel;
    QLabel *m_routesLabel;
    QLabel *m_timeLabel;
    QProgressBar *m_progress;
    QLabel *m_status;
};

} // namespace dno
