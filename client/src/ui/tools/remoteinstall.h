#pragma once

// «Установка с ISO» окна «Диски и резервные копии»: установка системы на хост с образа ISO этого
// компьютера. Хост выбирается радиокнопкой в дереве слева, его разметка и готовность (сеть, GRUB,
// место в /boot) проверяются запуском install_inspect (/partitions/runs). Образ разбирает ядро
// (POST /install/iso): пункт установки, ядро и initrd. Место для образа - свободное место диска (новый
// раздел), конец уменьшаемого раздела (данные остаются; так выбирается и системный диск) или раздел,
// который перезаписывается целиком (POST /install/targets). Без свободного места выбирается конец диска:
// последний раздел уменьшается на размер образа (подключённый ext4 не системы - на время отключается).
// У свободного места два варианта: начало и конец области. «Образ в память» (живой образ, rd.live.ram=1):
// раздел образа после загрузки не нужен, установщик может стереть весь диск (полная переустановка). «Начать установку»
// запускает install: образ потоком с ядра в раздел, ядро и initrd установщика в /boot, одноразовый
// пункт GRUB, перезагрузка (страница «Выполнение»; «Подготовка» - образ, установщик и место); когда экран установщика отвечает, окно «Установка - <хост>»
// открывается само (кнопка «Экран установки» - снова). «Убрать пункт загрузки» - install_cleanup.
// Установка идёт и без окна: снова открытое окно при выборе хоста подключается к ней
// (POST /partitions/runs/attach) и показывает ход, экран и «Прервать»; запуска нет, а экран установщика
// отвечает - кнопка «Экран установки» ведёт к нему. Экран установщика у обоих способов один: Xvnc на локальном
// сокете хоста и TLS для ядра на порту VNC хоста (окно VNC хоста), без пароля VNC. Раздел, куда этот образ уже записан, - отдельное место (written): образ
// не записывается заново. Способ «DNO Recovery по сети» (install с via: recovery) на диск хоста ничего не
// пишет: хост перезагружается в DNO Recovery (или уже в нём), ядро раздаёт ядро, initrd и LiveOS образа по
// HTTPS, установщик загружается в память. Место, «Образ в память» и «Сразу перезагрузить» у этого способа не
// нужны и скрыты (видны только поля выбранного способа); нужен живой образ и установленный DNO Recovery.

#include <QDialog>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>

class QCheckBox;
class QComboBox;
class QFormLayout;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QProgressBar;
class QPushButton;
class QSettings;
class QSplitter;
class QStackedWidget;
class QTimer;
class QTreeWidget;

namespace dno {

class CoreConnection;
class DeviceTreeView;
class HintLabel;
class PartitionBarWidget;

class RemoteInstallDialog : public QDialog
{
    Q_OBJECT

public:
    // Высота окна не следует за высотой по ширине (переносы подсказок, таблица, журнал): иначе Windows
    // при растягивании держит окно не ниже предпочтительной высоты содержимого.
    bool hasHeightForWidth() const override { return false; }
    enum Column { PlaceColumn = 0, SizeColumn, NoteColumn, ColumnCount };
    static constexpr int KeyRole = Qt::UserRole + 91;

    RemoteInstallDialog(CoreConnection *connection, const QJsonArray &tree, QWidget *parent = nullptr);

    // Окно внутри другого окна («Диски и резервные копии»): дочерний виджет, кнопки «Закрыть» нет.
    void setEmbedded();
    void handleEvent(const QString &type, const QJsonObject &data);

    DeviceTreeView *hostTree() const { return m_hosts; }
    QString hostIid() const { return m_iid; }
    QLabel *status() const { return m_status; }
    QLineEdit *isoEdit() const { return m_isoPath; }
    QComboBox *languageBox() const { return m_lang; }
    // Загрузка установщика: с экраном dno-tool (VNC, данные true) или прямо с ISO (false).
    QComboBox *screenBox() const { return m_screen; }
    QCheckBox *rebootBox() const { return m_reboot; }
    QCheckBox *ramBox() const { return m_ram; }
    // Способ запуска установщика: disk (раздел на диске хоста, GRUB) или recovery (DNO Recovery по сети).
    QComboBox *viaBox() const { return m_via; }
    bool viaRecovery() const;
    QWidget *placeBox() const { return m_placeBox; }
    QWidget *recoveryBox() const { return m_recoveryBox; }
    QTreeWidget *targets() const { return m_targets; }
    PartitionBarWidget *bars() const { return m_bars; }
    QPushButton *startButton() const { return m_start; }
    QPushButton *viewerButton() const { return m_viewer; }
    QPushButton *cleanupButton() const { return m_cleanup; }
    QPlainTextEdit *journal() const { return m_journal; }
    HintLabel *hint() const { return m_hint; }
    HintLabel *startReasonLabel() const { return m_startReason; }
    bool isRunning() const { return !m_runId.isEmpty(); }
    // Страницы: «Подготовка» (образ, установщик, место) и «Выполнение» (запуск, журнал).
    enum Page { PreparePage = 0, JobPage };
    int currentPage() const;
    void setPage(int page);
    bool canGoNext() const;
    void goNext();
    void goBack();
    QString runAction() const { return m_runAction; }

    // Сведения об образе (ответ POST /install/iso), проверка хоста (install-support), места для образа
    // (ответ POST /install/targets): тесты подставляют их без ядра.
    void applyIso(const QJsonObject &iso);
    void applySupport(const QJsonObject &support);
    void applyTargets(const QJsonObject &targets);
    QJsonObject iso() const { return m_iso; }
    QString targetKey() const { return m_targetKey; }
    void selectTarget(const QString &key);
    // Тело запуска install (без run_id); пусто - запуск невозможен, причина - startReason().
    QJsonObject requestBody() const;
    QString startReason() const;
    // Параметры экрана установщика (address, port, source) последнего запуска.
    QJsonObject vnc() const { return m_vnc; }

    bool startInspect();
    // Идущая на хосте установка (ответ POST /partitions/runs/attach, поле run): окно подключается к ней.
    void adoptRun(const QJsonObject &run);
    // Запуска нет, а экран установщика хоста отвечает (ответ attach, поле installer {address, port, source}):
    // кнопка «Экран установки» ведёт к нему.
    void adoptInstaller(const QJsonObject &installer);
    // Сеанс режима обслуживания хоста (GET /partitions/agents, событие partitions.agent): открытый сеанс
    // DNO Recovery позволяет запустить установщик без перезагрузки.
    void applyAgent(const QJsonObject &agent);
    bool recoverySession() const { return m_recoverySession; }
    // Запуск install без вопроса (его задаёт «Начать установку»).
    bool startInstall();
    bool startCleanup();
    void openIso(const QString &path);
    void openViewer();

signals:
    void runningChanged(bool running);
    void navigationChanged();

public slots:
    void reject() override;

protected:
    void closeEvent(QCloseEvent *event) override;

private:
    void build(const QJsonArray &tree);
    void hostChanged();
    void attachOrInspect();
    // Сеанс Recovery, затем проверка хоста (хост в сеансе Recovery не проверяется: SSH системы там нет).
    void refreshHost();
    void updateHint();
    void viaChanged();
    // Видимость полей по способу установки.
    void applyVia();
    void browseIso();
    void loadTargets();
    void rebuildTargets();
    void updateActions();
    void askStart();
    void setRunning(const QString &runId, const QString &action);
    void onFinished(const QJsonObject &data);
    void onInstall(const QJsonObject &data);
    void log(const QString &line);
    bool confirmClose();
    void saveState();
    // Размер корня живого образа выбранного места: образа в разделе хоста или файла ISO.
    qint64 liveSize() const;
    QString hostName() const;
    QJsonObject target() const;

    CoreConnection *m_connection;
    QString m_iid;
    QHash<QString, QString> m_names;
    DeviceTreeView *m_hosts = nullptr;
    QLineEdit *m_search = nullptr;
    QTimer *m_hostTimer = nullptr;
    QSplitter *m_split = nullptr;
    QStackedWidget *m_pages = nullptr;
    QLabel *m_title = nullptr;
    HintLabel *m_hint = nullptr;
    HintLabel *m_startReason = nullptr;
    QLineEdit *m_isoPath = nullptr;
    QLabel *m_isoInfo = nullptr;
    PartitionBarWidget *m_bars = nullptr;
    QTreeWidget *m_targets = nullptr;
    QComboBox *m_lang = nullptr;
    QComboBox *m_screen = nullptr;
    QCheckBox *m_reboot = nullptr;
    QCheckBox *m_ram = nullptr;
    QComboBox *m_via = nullptr;
    QFormLayout *m_form = nullptr;
    QWidget *m_placeBox = nullptr;
    QWidget *m_recoveryBox = nullptr;
    QPushButton *m_start = nullptr;
    QPushButton *m_viewer = nullptr;
    QPushButton *m_cleanup = nullptr;
    QProgressBar *m_progress = nullptr;
    QPlainTextEdit *m_journal = nullptr;
    QLabel *m_status = nullptr;
    QWidget *m_closeButton = nullptr;
    QSettings *m_settings = nullptr;

    QJsonObject m_iso;
    QJsonObject m_support;
    QJsonObject m_targetsData;
    QString m_fingerprint;
    QString m_targetKey;
    QJsonObject m_vnc;
    QString m_runId;
    QString m_runAction;
    QString m_isoError;
    int m_isoRequest = 0;
    int m_targetsRequest = 0;
    int m_attachRequest = 0;
    bool m_syncing = false;
    // Экран установщика найден при открытии окна (а не получен от своего запуска).
    bool m_installerFound = false;
    bool m_recoverySession = false;
    int m_agentsRequest = 0;
};

} // namespace dno
