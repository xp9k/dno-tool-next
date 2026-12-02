#pragma once

// «Диагностика»: параллельная проверка SSH, Veyon и VNC на хостах, отмеченных в дереве.
// Проверки выполняет ядро (`/diagnostics/runs`, события `diagnostics.*`), окно показывает
// таблицу с группами проверок, фильтры со счётчиками, подробности по хосту и журнал,
// собирает отчёты. Вид окна - QSettings("dno-tool", "diagnostics").

#include <QDialog>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QSet>
#include <QStringList>
#include <QTextBrowser>

#include <deque>

class QButtonGroup;
class QCheckBox;
class QLineEdit;
class QPlainTextEdit;
class QProgressBar;
class QPushButton;
class QSettings;
class QSplitter;
class QTabWidget;
class QTableWidget;
class QTableWidgetItem;
class QAction;
class QTimer;

namespace dno {

class CoreConnection;
class DeviceTreeView;
class GroupedHeaderView;

// Результат одной проверки (как его прислало ядро).
struct DiagnosticsResult {
    QString iid;
    QString key;
    QString state;      // pending, running, success, warning, error, unavailable, skipped, cancelled
    QString stateText;  // подпись состояния
    QString icon;
    QString text;
    QString detail;
    double duration = 0;
    double timestamp = 0;
};

// Подробности по хосту: значки `icon:<тема>/<ключ>` берутся из темы иконок.
class DiagnosticsDetailsView : public QTextBrowser
{
    Q_OBJECT

public:
    using QTextBrowser::QTextBrowser;

protected:
    QVariant loadResource(int type, const QUrl &name) override;
};

class DiagnosticsDialog : public QDialog
{
    Q_OBJECT

public:
    DiagnosticsDialog(CoreConnection *connection, const QJsonArray &tree, QWidget *parent = nullptr);

    void handleEvent(const QString &type, const QJsonObject &data);

    DeviceTreeView *tree() const { return m_tree; }
    QTableWidget *table() const { return m_table; }
    QPushButton *runButton() const { return m_runButton; }
    QPushButton *abortButton() const { return m_abortButton; }
    QProgressBar *progress() const { return m_progress; }
    QCheckBox *componentCheck(const QString &component) const { return m_compChecks.value(component); }
    QButtonGroup *filterGroup() const { return m_filterGroup; }
    QTextBrowser *details() const { return m_details; }
    QPlainTextEdit *log() const { return m_log; }
    GroupedHeaderView *groupedHeader() const { return m_header; }
    bool isRunning() const { return m_running; }
    QString hostStatus(const QString &iid) const;
    QString report(const QStringList &iids = {}) const;
    void toggleGroup(const QString &component, int expand = -1);
    int checkColumn(const QString &key) const { return m_checkCol.value(key, -1); }
    int groupColumn(const QString &component) const { return m_groupCol.value(component, -1); }
    int hostRow(const QString &iid) const { return m_hostRow.value(iid, -1); }
    void retryProblems();
    void retrySelected();

public slots:
    void reject() override;

protected:
    void closeEvent(QCloseEvent *event) override;

private:
    void buildUi(QWidget *content);
    void restoreState();
    void saveState();
    bool confirmClose();
    void shutdownRun();

    QStringList selectedComponents() const;
    void componentsChanged();
    void rebuildTable();
    void applyGroupVisibility();
    QString componentOfColumn(int column) const;
    void groupSummary(const QString &iid, const QString &component, QString *icon, QString *text, QString *tooltip) const;
    void updateGroupCells(const QString &iid, const QStringList &components = {});
    void setCheckIcon(QTableWidgetItem *item);

    void run(const QList<QJsonObject> &devices = {}, bool retry = false);
    void setStatus(const QString &text, int value = -1, int maximum = -1);
    void setRunning(bool running);
    void updateRunButton();
    void updateMenuActions();
    void abortRun();
    void flushResults();
    void onProgress(int completed, int active, int waiting);
    void applyResult(const DiagnosticsResult &result);
    void onFinished();
    void refreshSummary();
    void applyFilters();
    QString selectedIid() const;
    QString iconUrl(const QString &key) const;
    QString resultHtml(const DiagnosticsResult &result) const;
    QString detailsDocument(const QString &iid) const;
    void showDetails();
    void currentCellChanged(int row, int column);
    void showTableMenu(const QPoint &pos);
    void copyHost();
    void saveReport();
    void tableDoubleClicked(int row, int column);
    void openHostReport(int row);
    QString deviceName(const QString &iid) const;
    QString deviceHost(const QString &iid) const;

    CoreConnection *m_connection;
    QSettings *m_settings;

    QHash<QString, int> m_hostRow;
    QHash<int, QString> m_rowHost;
    QHash<QString, QString> m_rowHostName;
    QHash<QString, QHash<QString, QString>> m_hostLogs;
    QHash<QString, int> m_checkCol;
    QHash<int, QString> m_colCheck;
    QHash<QString, int> m_groupCol;
    QHash<int, QString> m_colGroup;
    QList<QString> m_groupKeys;
    QSet<QString> m_expanded;

    QString m_runId;
    bool m_running = false;
    bool m_aborting = false;
    QHash<QString, QHash<QString, DiagnosticsResult>> m_results;
    QHash<QString, QJsonObject> m_devices;
    QStringList m_deviceOrder;
    QSet<QString> m_activeIids;
    std::deque<DiagnosticsResult> m_resultQueue;
    QList<QJsonObject> m_runDevices;
    int m_progressCounts[3] = {0, 0, 0};
    QString m_lastOutcome = QStringLiteral("Готово");
    QString m_statusText = QStringLiteral("Готово");
    bool m_showSuccesses = false;
    QString m_detailsHtml;
    QString m_detailsIid;
    bool m_closing = false;

    QHash<QString, QCheckBox *> m_compChecks;
    QPushButton *m_runButton;
    QPushButton *m_abortButton;
    QPushButton *m_retryButton;
    QAction *m_retryProblemsAction;
    QAction *m_retryHostAction;
    QPushButton *m_reportButton;
    QAction *m_copyHostAction;
    QProgressBar *m_progress;
    QSplitter *m_splitter;
    DeviceTreeView *m_tree;
    QWidget *m_treePanel;
    QLineEdit *m_treeSearch;
    QButtonGroup *m_filterGroup;
    QLineEdit *m_search;
    QTableWidget *m_table;
    GroupedHeaderView *m_header;
    DiagnosticsDetailsView *m_details;
    QPlainTextEdit *m_log;
    QTabWidget *m_bottomTabs;
    QSplitter *m_detailsSplitter;
    QTimer *m_timer;
};

} // namespace dno
