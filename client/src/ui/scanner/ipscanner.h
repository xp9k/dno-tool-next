#pragma once

#include <QDialog>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QPair>
#include <QSet>
#include "ui/common/filterproxy.h"
#include <QSortFilterProxyModel>
#include <QStringList>
#include <QTimer>
#include <QTreeView>

class QButtonGroup;
class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QMenu;
class QProgressBar;
class QPushButton;
class QRadioButton;
class QSlider;
class QStandardItem;
class QStandardItemModel;
class QTableWidget;
class QToolButton;
class QVBoxLayout;

namespace dno {

class CheckableComboBox;
class CoreConnection;
class CredentialSelector;
class CredentialSource;
class MotionTracker;
class ThreadCountSlider;

// Порты сканирования в порядке показа: [порт, включён].
using ScannerPorts = QList<QPair<int, bool>>;

// Наибольшее число адресов скана и строк результатов.
inline constexpr int MaxScanAddresses = 65536;

// Ключи сортировки: IP с нулями до трёх цифр в октете («192.168.003.007»), порты с нулями
// до пяти цифр (ICMP и пусто отдельно).
QString scannerZeroPadIp(const QString &ip);
QString scannerPortsSortKey(const QString &portsText);
// Подсеть папки результата: маска из поля диапазона (подсеть или одиночный адрес),
// для диапазонов через дефис - /24 от адреса хоста.
QString scannerSubnetFor(const QString &input, const QString &ip);

// Прокси дерева результатов: сортировка по ключам SortRole только по щелчку заголовка
// (без пересортировки во время скана), фильтр по тексту (имя, IP, MAC) и типу.
class ScannerSortProxyModel : public FilterProxyModel
{
public:
    explicit ScannerSortProxyModel(QObject *parent = nullptr);

    // Новый фильтр без пересортировки строк.
    void setFilter(const QString &search, const QString &type);

    QString searchText; // уже в нижнем регистре (casefold)
    QString deviceType;

protected:
    bool filterAcceptsRow(int row, const QModelIndex &parent) const override;
};

// Итог хоста от ядра (событие scan.results).
struct ScanHostResult {
    QString host;
    QString hostname;
    bool online = false;
    QStringList ports; // номера портов или «icmp»
    QString mac;
    QString deviceType;
    QString typeReason;
    QString state; // scan, scan2, done
    QString icon;
    QList<QPair<QString, QString>> probes; // «TCP:22» -> состояние
    static ScanHostResult fromJson(const QJsonObject &item);
};

// Дерево результатов сканирования: папки-подсети и хосты в колонках.
class IPScannerTree : public QTreeView
{
    Q_OBJECT

public:
    // ColStream есть только у сканера, открытого из настроек камер (addStreamColumn).
    enum Column { ColName, ColIp, ColPorts, ColMac, ColType, ColState, ColStream };
    enum Role {
        SortRole = Qt::UserRole + 101,
        KindRole,      // folder или host
        ScanStateRole, // online, offline, unverified
        LastCheckRole, // последнее обработанное состояние отметки
        DeviceRole,    // хост для импорта (формат hosts.json)
        StreamRole,    // итог поиска видеопотока (ячейка ColStream)
    };

    explicit IPScannerTree(QWidget *parent = nullptr);

    QStandardItemModel *sourceModel() const { return m_model; }
    ScannerSortProxyModel *proxy() const { return m_proxy; }
    const QHash<QString, QStandardItem *> &hosts() const { return m_hosts; }
    const QHash<QString, QStandardItem *> &folders() const { return m_folders; }

    // Папки по имени, хосты внутри - по колонке (в прокси).
    void sortRecursive(int column, Qt::SortOrder order);
    void applySavedSort(int column, Qt::SortOrder order);
    void clearTree();
    QStandardItem *addFolder(const QString &name);
    void updateDevice(QStandardItem *folder, const ScanHostResult &result);
    // Колонка «Поток»: добавляется один раз, до первых результатов.
    void addStreamColumn();
    // Итог поиска видеопотока хоста (событие scan.streams); check - отметить хост с найденным потоком.
    void setStream(const QString &host, const QJsonObject &stream, bool check);
    void clearStreams();
    // Отмеченные доступные хосты в формате hosts.json (name, host, mac_address); у сканера камер ещё
    // stream_address (адрес потока или его сервера) и stream_credential_iid (данные, с которыми он найден).
    QList<QJsonObject> checkedDevices() const;
    // Хосты по тексту колонки «Тип» в порядке обхода (без пустых типов).
    QList<QPair<QString, QList<QStandardItem *>>> devicesByType() const;
    int checkDevicesByType(const QString &type);
    void updateParentCheckState(QStandardItem *child);
    QMenu *buildTypeMenu();

    static QString stateText(bool online, const QString &state);
    static QString typeTooltip(const QString &type, const QString &reason);

private:
    void addDevice(QStandardItem *folder, const ScanHostResult &result);
    void onItemChanged(QStandardItem *item);
    void setChildrenCheckState(QStandardItem *parent, Qt::CheckState state);
    void updateSortIndicators(int column, Qt::SortOrder order);

    QStandardItemModel *m_model;
    ScannerSortProxyModel *m_proxy;
    QHash<QString, QStandardItem *> m_folders;
    QHash<QString, QStandardItem *> m_hosts;
};

// Редактор портов сканирования: таблица «Порт / Включен».
class PortsEditorDialog : public QDialog
{
    Q_OBJECT

public:
    explicit PortsEditorDialog(const ScannerPorts &ports, QWidget *parent = nullptr);
    ScannerPorts ports() const { return m_ports; }
    QTableWidget *table() const { return m_table; }
    void addPortRow(int port, bool enabled);
    void save();

private:
    void loadPorts();
    void addPort();
    void removeSelected();

    ScannerPorts m_ports;
    QTableWidget *m_table;
};

// Окно «Сканер хостов». Скан выполняет ядро (POST /scanner/scans), итоги приходят
// событиями scan.results / scan.phase / scan.finished; окно одно на главное окно и
// переживает закрытие (результаты остаются до «Очистить результаты»).
class IPScannerDialog : public QDialog
{
    Q_OBJECT

public:
    explicit IPScannerDialog(CoreConnection *connection, QWidget *parent = nullptr);

    // Сканер настроек камер: поиск видеопотоков у найденных хостов. У сканера главного окна и мастера настройки
    // ни флажка, ни колонки, ни запроса к камерам нет. knownHosts - адреса уже добавленных камер: их потоки
    // показываются, но сами не отмечаются.
    void setCameraMode(CredentialSource *source, const QString &credentialIid, const QStringList &knownHosts);
    void addKnownHosts(const QStringList &hosts);
    // Тело запроса скана (POST /scanner/scans).
    QJsonObject scanRequest() const;

    // Событие ядра (главное окно передаёт события сканера).
    void handleEvent(const QString &type, const QJsonObject &data);
    void connectionLost();
    bool scanInProgress() const { return m_scanInProgress; }
    bool isBusy() const { return m_scanInProgress || m_starting; }
    bool isLoaded() const { return m_loaded; }
    ScannerPorts ports() const { return m_ports; }

    void startScan();
    void cancelScan();
    void clearResults();
    void exportResultsTo(const QString &path);
    // Снять отметки хостов, добавленных в дерево.
    void uncheckHosts(const QStringList &ips);
    // Снимок и тесты: показать итоги без ядра, как завершённый скан.
    void simulateScan(const QJsonArray &items, int total, int scanned, int found, const QJsonArray &streams = {});

    QLineEdit *ipInput() const { return m_ipInput; }
    QToolButton *scanButton() const { return m_scanButton; }
    QLabel *rangeHint() const { return m_rangeHint; }
    QLabel *statusLabel() const { return m_statusLabel; }
    QLabel *selectionLabel() const { return m_selectionLabel; }
    QRadioButton *radio(int id) const;
    QCheckBox *resolveNames() const { return m_checkResolveNames; }
    QCheckBox *resolveMac() const { return m_checkResolveMac; }
    QCheckBox *resolveType() const { return m_checkResolveType; }
    QCheckBox *usePortSignatures() const { return m_checkUsePortSignatures; }
    QCheckBox *udpProbes() const { return m_checkUdpProbes; }
    QToolButton *advancedToggle() const { return m_advancedToggle; }
    QWidget *advancedPanel() const { return m_advancedPanel; }
    ThreadCountSlider *threadsSlider() const { return m_threadsSlider; }
    QSlider *pingTimeoutSlider() const { return m_pingTimeoutSlider; }
    QLabel *pingTimeoutLabel() const { return m_pingTimeoutValueLabel; }
    QComboBox *pingBackendCombo() const { return m_pingBackendCombo; }
    QLabel *pingBackendNotice() const { return m_pingBackendNotice; }
    CheckableComboBox *portCombo() const { return m_portCombo; }
    QPushButton *editPortsButton() const { return m_editPortsButton; }
    MotionTracker *motionTracker() const { return m_motionTracker; }
    QProgressBar *progressBar() const { return m_progressBar; }
    QLineEdit *searchInput() const { return m_searchInput; }
    QComboBox *typeFilter() const { return m_typeFilter; }
    QPushButton *selectAllButton() const { return m_selectAllButton; }
    QPushButton *selectNoneButton() const { return m_selectNoneButton; }
    QPushButton *clearButton() const { return m_clearButton; }
    QPushButton *exportButton() const { return m_exportButton; }
    QPushButton *importButton() const { return m_importButton; }
    IPScannerTree *resultsTree() const { return m_resultsTree; }
    // Только у сканера настроек камер, иначе nullptr.
    QCheckBox *findStreams() const { return m_checkStreams; }
    CredentialSelector *streamCredential() const { return m_streamCredential; }

signals:
    void devicesExported(const QList<QJsonObject> &devices);
    // Настройки ядра применены (первое открытие окна).
    void loaded();
    void scanFinished();

protected:
    void showEvent(QShowEvent *event) override;
    void closeEvent(QCloseEvent *event) override;
    void reject() override;

private:
    void initUi();
    void loadSettings(bool availabilityOnly);
    void applySettings(const QJsonObject &settings, bool availabilityOnly);
    void refreshPingBackends();
    void rebuildPortCombo();
    void toggleAdvanced(bool expanded);
    void updateRangeHint();
    void filterResults();
    void scheduleResultSummary();
    void refreshResultSummary();
    void markResults(bool checked);
    void setPingTimeoutValue(int value);
    void onSortIndicatorChanged(int column, Qt::SortOrder order);
    void setInputsEnabled(bool enabled);
    void onScanButtonClicked();
    void failStart();
    void saveAndStart(int total);
    void onScanStarted(const QString &scanId, int total);
    void dispatch(const QString &type, const QJsonObject &data);
    void onResults(const QJsonArray &items);
    void onStreams(const QJsonArray &items);
    bool streamsEnabled() const;
    QString foundText() const;
    void onPhase(const QString &name, int done, int total, int found);
    void onFinished(const QJsonObject &data);
    void finishScanUi();
    void updateStatusLabel();
    bool acceptScanEvent() const { return m_scanInProgress && !m_clearPending; }
    void updateResults(const ScanHostResult &result);
    void exportResults();
    void exportScannedDevices();
    void openPortsEditor();
    void radioGroupClicked();
    QJsonArray portsJson() const;

    CoreConnection *m_connection;
    ScannerPorts m_ports;
    QString m_preferredPingBackend = QStringLiteral("system");
    bool m_icmplibAvailable = true;
    QString m_icmplibReason;
    int m_pingTimeoutMs = 1000;
    bool m_loaded = false;
    bool m_userEditedRange = false;

    int m_totalHosts = 0;
    int m_hostsScanned = 0;
    int m_found = 0;
    QStringList m_phaseOrder;
    bool m_scanInProgress = false;
    bool m_starting = false;
    bool m_cancelRequested = false;
    bool m_cancelAfterStart = false;
    bool m_closingAfterAbort = false;
    bool m_clearPending = false;
    QString m_outcome = QStringLiteral("success");
    QString m_scanError;
    bool m_resultLimitReached = false;
    QString m_scanId;
    QList<QPair<QString, QJsonObject>> m_pendingEvents;
    int m_rangeSeq = 0;
    // Поиск видеопотоков идущего или последнего скана.
    bool m_streamsRequested = false;
    QString m_streamCredentialIid;
    int m_streams = 0;
    QSet<QString> m_knownHosts;

    QLineEdit *m_ipInput = nullptr;
    QToolButton *m_scanButton = nullptr;
    QLabel *m_rangeHint = nullptr;
    QRadioButton *m_radio1 = nullptr;
    QRadioButton *m_radio2 = nullptr;
    QRadioButton *m_radio3 = nullptr;
    QButtonGroup *m_radioGroup = nullptr;
    CheckableComboBox *m_portCombo = nullptr;
    QPushButton *m_editPortsButton = nullptr;
    ThreadCountSlider *m_threadsSlider = nullptr;
    QCheckBox *m_checkResolveNames = nullptr;
    QCheckBox *m_checkResolveMac = nullptr;
    QCheckBox *m_checkResolveType = nullptr;
    QCheckBox *m_checkUsePortSignatures = nullptr;
    QCheckBox *m_checkUdpProbes = nullptr;
    QCheckBox *m_checkStreams = nullptr;
    CredentialSelector *m_streamCredential = nullptr;
    QVBoxLayout *m_controlsLayout = nullptr;
    QToolButton *m_advancedToggle = nullptr;
    QWidget *m_advancedPanel = nullptr;
    QSlider *m_pingTimeoutSlider = nullptr;
    QLabel *m_pingTimeoutValueLabel = nullptr;
    QComboBox *m_pingBackendCombo = nullptr;
    QLabel *m_pingBackendNotice = nullptr;
    MotionTracker *m_motionTracker = nullptr;
    QPushButton *m_clearButton = nullptr;
    QLabel *m_statusLabel = nullptr;
    QProgressBar *m_progressBar = nullptr;
    QLineEdit *m_searchInput = nullptr;
    QComboBox *m_typeFilter = nullptr;
    QPushButton *m_selectAllButton = nullptr;
    QPushButton *m_selectNoneButton = nullptr;
    IPScannerTree *m_resultsTree = nullptr;
    QTimer m_summaryTimer;
    QLabel *m_selectionLabel = nullptr;
    QPushButton *m_exportButton = nullptr;
    QPushButton *m_importButton = nullptr;
};

} // namespace dno
