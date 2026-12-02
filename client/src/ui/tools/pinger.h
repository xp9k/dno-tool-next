#pragma once

// «Ping-мониторинг»: опрос нескольких хостов раз в секунду и график задержек. Опрос ведёт
// сеанс ядра (`/pinger/sessions`, события `pinger.*`), список хостов, отметки и цвета
// хранятся в settings.json (`/pinger/settings`). Данные графика и статистика - в окне.

#include <QColor>
#include <QDialog>
#include <QElapsedTimer>
#include <QHash>
#include <QJsonObject>
#include <QSet>
#include <QStringList>

#include <deque>
#include <memory>
#include <optional>

class QCheckBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QTimer;
class QTreeWidget;
class QTreeWidgetItem;

namespace dno {

class CoreConnection;
class PingPlot;

class PingerDialog : public QDialog
{
    Q_OBJECT

public:
    explicit PingerDialog(CoreConnection *connection, QWidget *parent = nullptr,
                          const QString &target = QStringLiteral("8.8.8.8"));

    void handleEvent(const QString &type, const QJsonObject &data);

    QTreeWidget *hostsTree() const { return m_hostsTree; }
    QLineEdit *newHostInput() const { return m_newHostInput; }
    QPushButton *addHostButton() const { return m_addHostButton; }
    QPushButton *toggleButton() const { return m_toggleButton; }
    QPushButton *pauseButton() const { return m_pauseButton; }
    QCheckBox *followCheckbox() const { return m_followCheckbox; }
    QLabel *statusLabel() const { return m_statusLabel; }
    PingPlot *plot() const { return m_plot; }
    bool isLoaded() const { return m_loaded; }
    bool isRunning() const { return m_running; }
    QTreeWidgetItem *findHostItem(const QString &host) const;
    int sampleCount(const QString &host) const { return m_sampleCount.value(host); }

signals:
    void loaded();

public slots:
    void reject() override;
    void done(int result) override;

private:
    struct PersistQueue {
        bool inFlight = false;
        std::optional<QJsonObject> next;
    };

    static void sendPersist(CoreConnection *connection, const std::shared_ptr<PersistQueue> &queue,
                            const QJsonObject &body);
    void buildUi();
    void openSession();
    void loadHosts(const QString &target);
    void appendHostItem(const QString &host, bool checked);
    void persistHosts();
    void addHost();
    void removeSelectedHosts();
    void showContextMenu(const QPoint &pos);
    void changeColor(const QList<QTreeWidgetItem *> &items);
    void checkAllHosts();
    void uncheckAllHosts();
    void clearResults();
    void itemChanged(QTreeWidgetItem *item, int column);
    QStringList checkedHosts() const;

    void toggleRunning(bool checked);
    void togglePaused(bool checked);
    void pausePing();
    void resumePing();
    QColor pickColor(const QString &host);
    void applyItemColor(QTreeWidgetItem *item);
    void resetHostData(const QString &host);
    void recomputeYMax();
    void startHost(const QString &host, bool resetData = true);
    void stopHost(const QString &host, bool clearView = true);
    void startPing();
    void stopPing();
    void hostError(const QString &host, const QString &message);
    void updateHost(const QString &host, double delay, bool upperBound);
    void refreshPlot();
    void updateStatus(const QString &message = QString());
    double now() const;

    CoreConnection *m_connection;
    QString m_sessionId;
    bool m_loaded = false;
    QElapsedTimer m_clock;

    bool m_running = false;
    bool m_paused = false;
    double m_pauseStarted = -1;
    double m_sessionStart = -1;

    QHash<QString, QString> m_workers;  // хост -> номер потока ядра
    QStringList m_pendingStarts;        // запуск до открытия сеанса
    QHash<QString, int> m_sampleCount;
    QSet<QString> m_dirtyHosts;
    double m_elapsed = 0;
    QHash<QString, QColor> m_colors;
    QHash<QString, QString> m_savedColors;
    QHash<QString, std::deque<double>> m_dataTimes;
    QHash<QString, std::deque<double>> m_dataDelays;
    QHash<QString, int> m_lossCount;
    double m_viewWindow = 300.0;
    double m_yMax = 0.0;
    std::shared_ptr<PersistQueue> m_persist = std::make_shared<PersistQueue>();

    QTreeWidget *m_hostsTree;
    QLineEdit *m_newHostInput;
    QPushButton *m_addHostButton;
    PingPlot *m_plot;
    QPushButton *m_pauseButton;
    QPushButton *m_toggleButton;
    QLabel *m_statusLabel;
    QCheckBox *m_followCheckbox;
    QTimer *m_plotTimer;
};

} // namespace dno
