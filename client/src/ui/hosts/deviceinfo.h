#pragma once

// Карточка устройства: дерево разделов (сводка, группы, разделы), таблица выбранного
// раздела с поиском, диагностика, ход сбора, отчёт и сравнение снимков. Сбор, кэш,
// отчёт и сравнение выполняет ядро (`/hosts/{iid}/device-info`, события
// `device_info.*`); снимок в окне - JSON формата snapshot_data.

#include <QAbstractTableModel>
#include <QDialog>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QSortFilterProxyModel>

class QAction;
class QCheckBox;
class QLabel;
class QLineEdit;
class QProgressBar;
class QPushButton;
class QSplitter;
class QTableView;
class QTextBrowser;
class QTimer;
class QToolButton;
class QTreeWidget;
class QTreeWidgetItem;

namespace dno {

class CoreConnection;

// Подпись статуса раздела или снимка.
QString deviceInfoStatusLabel(const QString &status);

class DeviceInfoTableModel : public QAbstractTableModel
{
    Q_OBJECT

public:
    using QAbstractTableModel::QAbstractTableModel;
    // rows - строки ячеек {display, value}.
    void setRows(const QStringList &columns, const QJsonArray &rows);
    void setQuery(const QString &query) { m_query = query; }
    int rowCount(const QModelIndex &parent = {}) const override;
    int columnCount(const QModelIndex &parent = {}) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    QVariant headerData(int section, Qt::Orientation orientation, int role = Qt::DisplayRole) const override;
    // Ключ сортировки: числа раньше текста, пустые значения в конце.
    bool lessThan(const QModelIndex &left, const QModelIndex &right) const;
    QStringList columns() const { return m_columns; }

private:
    QStringList m_columns{QStringLiteral("Свойство"), QStringLiteral("Значение")};
    QJsonArray m_rows;
    QString m_query;
};

class DeviceInfoFilter : public QSortFilterProxyModel
{
    Q_OBJECT

public:
    explicit DeviceInfoFilter(QObject *parent = nullptr);

protected:
    bool lessThan(const QModelIndex &left, const QModelIndex &right) const override;
};

class DeviceInfoDialog : public QDialog
{
    Q_OBJECT

public:
    DeviceInfoDialog(CoreConnection *connection, const QString &iid, const QJsonObject &host, bool online,
                     QWidget *parent = nullptr);
    ~DeviceInfoDialog() override;

    QString iid() const { return m_iid; }
    void handleEvent(const QString &type, const QJsonObject &data);
    void setOnline(bool online) { m_online = online; }
    // Сбор: full - все разделы, section - выбранный раздел.
    void startFetch();
    void refreshCategory();
    void stopFetch();
    bool busy() const { return !m_requestId.isEmpty(); }
    // Ключ выбранного узла дерева: __summary__, __group__:<группа> или имя раздела.
    QString currentKey() const;
    void selectKey(const QString &key);
    QJsonObject snapshot() const { return m_snapshot; }

    QTreeWidget *tree() const { return m_tree; }
    QTableView *table() const { return m_table; }
    DeviceInfoFilter *proxy() const { return m_proxy; }
    QLineEdit *search() const { return m_search; }
    QCheckBox *everywhere() const { return m_everywhere; }
    QLabel *statusLabel() const { return m_status; }
    QLabel *noteLabel() const { return m_note; }
    QPushButton *refreshButton() const { return m_refresh; }
    QAction *previousAction() const { return m_previousAction; }
    QTextBrowser *details() const { return m_details; }

signals:
    // Каталог разделов получен и окно заполнено.
    void ready();
    // Сбор закончен (снимок обновлён).
    void fetched();

protected:
    void done(int result) override;
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    void buildUi();
    void populateTree(const QJsonObject &catalog);
    void start(const QString &profile, const QStringList &names);
    void scheduleRender();
    void render();
    void fitColumns();
    QString ownerName() const;
    QJsonArray summaryRows(const QJsonObject &snapshot) const;
    QJsonObject displaySnapshot() const;
    void showTreeMenu(const QPoint &pos);
    void showCopyMenu(const QPoint &pos);
    void copyRows(const QList<QStringList> &rows);
    void copySelection();
    void copyTableRows(bool all);
    void saveReport();
    void compare();
    void restoreGeometryState();
    void saveGeometryState();

    CoreConnection *m_connection;
    QString m_iid;
    QJsonObject m_host;
    bool m_online = false;
    QString m_endpoint;
    QJsonObject m_catalog;
    QJsonObject m_snapshot;
    QJsonObject m_previous;
    QString m_cacheRequestId;
    bool m_cacheFresh = false;
    QString m_requestId;
    QList<QPair<QString, QJsonObject>> m_earlyEvents;  // события до ответа на запуск
    bool m_cancelling = false;
    bool m_loaded = false;
    QString m_shownKey;
    QString m_lastRender;
    QHash<QString, QPair<int, Qt::SortOrder>> m_sorts;
    QHash<QString, QTreeWidgetItem *> m_categoryItems;

    QLineEdit *m_search;
    QCheckBox *m_everywhere;
    QAction *m_previousAction;
    QSplitter *m_splitter;
    QTreeWidget *m_tree;
    QTableView *m_table;
    DeviceInfoTableModel *m_model;
    DeviceInfoFilter *m_proxy;
    QLabel *m_note;
    QToolButton *m_detailsButton;
    QTextBrowser *m_details;
    QProgressBar *m_progress;
    QLabel *m_status;
    QPushButton *m_refresh;
    QPushButton *m_save;
    QTimer *m_renderTimer;
    QTimer *m_startTimer;
    QTimer *m_fitTimer;
};

} // namespace dno
