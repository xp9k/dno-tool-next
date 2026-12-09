#pragma once

// «Снимки ФС»: снимки корня и /home хостов (btrfs - тома, ext4 - копии rsync с жёсткими
// ссылками) и папки пользователей. Хосты отмечаются в дереве, «Найти снимки» показывает снимки
// и пользователей в строках хостов, выбранные снимки восстанавливаются или удаляются, новые
// создаются на отмеченных хостах; папки пользователей сохраняются архивами на этот компьютер и
// разворачиваются из архива в папку пользователя или в /etc/skel. Работу выполняет ядро
// (`/snapshots/runs`, `/snapshots/archives`, события `snapshots.*`) в пуле заданий.
// Вид окна - раздел [ui.snapshots] config.conf.

#include <QDialog>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QStringList>

class QAction;
class QComboBox;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QProgressBar;
class QPushButton;
class QRadioButton;
class QSettings;
class QTreeWidget;
class QSplitter;
class QStandardItem;

namespace dno {

class CoreConnection;
class DeviceTreeView;

struct SnapshotEntry {
    QString id;
    QString name;
    QString comment;
    QString kind;  // manual, pre-restore
    QString restoredFrom;
    double created = 0;
    bool mounted = false;
};

struct SnapshotTarget {
    QString target;  // root, home
    QString path;
    QString fstype;
    QString backend;  // btrfs (подмена тома), btrfs-copy (снимок тома и копирование), rsync
    QString method;   // способ словами
    QString store;    // где лежат снимки
    QString reason;
    bool supported = false;
    bool pendingReboot = false;
    QStringList warnings;
    double free = -1;
    QList<SnapshotEntry> snapshots;
};

struct SnapshotHost {
    QString state;  // queued, connecting, running, done, failed, cancelled, rebooting, lost
    QString phase;
    QString error;
    double percent = -1;
    bool cancellable = true;
    QStringList warnings;
    bool scanned = false;
    QHash<QString, SnapshotTarget> targets;
    QList<QPair<QString, bool>> users;  // имя, вошёл в систему
};

// Окно «Развернуть папку пользователя»: архивы каталога, куда и как развернуть.
class ProfileDeployDialog : public QDialog
{
    Q_OBJECT

public:
    ProfileDeployDialog(CoreConnection *connection, const QString &directory, int hosts, QWidget *parent = nullptr);

    void reload();
    QString directory() const;
    QString archive() const;
    QString archiveUser() const;
    QString archiveTitle() const;
    QString action() const;  // deploy, skel
    QString user() const;
    QString mode() const;    // replace, merge
    // Пользователь в системе: logout - завершить его сеанс, refuse - не разворачивать, force - развернуть поверх.
    QString sessionPolicy() const;
    bool force() const;
    bool logout() const;
    QJsonObject options() const;
    QTreeWidget *archives() const { return m_archives; }
    QLineEdit *directoryEdit() const { return m_directory; }
    QLineEdit *userEdit() const { return m_user; }
    QRadioButton *skelRadio() const { return m_skel; }
    QRadioButton *mergeRadio() const { return m_merge; }
    QComboBox *sessionCombo() const { return m_session; }
    QPushButton *deployButton() const { return m_deploy; }

signals:
    void loaded();

private:
    void updateState();
    void deleteSelected();

    CoreConnection *m_connection;
    QLineEdit *m_directory = nullptr;
    QTreeWidget *m_archives = nullptr;
    QRadioButton *m_toUser = nullptr;
    QRadioButton *m_skel = nullptr;
    QLineEdit *m_user = nullptr;
    QRadioButton *m_replace = nullptr;
    QRadioButton *m_merge = nullptr;
    QComboBox *m_session = nullptr;
    QLabel *m_info = nullptr;
    QPushButton *m_deploy = nullptr;
    QPushButton *m_remove = nullptr;
    QString m_userEdited;
};

class SnapshotsDialog : public QDialog
{
    Q_OBJECT

public:
    enum Column { HostColumn = 0, FsColumn, RootColumn, HomeColumn, UsersColumn, ProgressColumn, StateColumn, ColumnCount };
    // Вариант окна: всё сразу, только снимки / и /home, только папки пользователей.
    enum Mode { AllMode = 0, SnapshotsMode, ProfilesMode };
    static constexpr int ChoiceRole = Qt::UserRole + 60;
    static constexpr int ProgressRole = Qt::UserRole + 61;

    SnapshotsDialog(CoreConnection *connection, const QJsonArray &tree, QWidget *parent = nullptr);

    void handleEvent(const QString &type, const QJsonObject &data);
    // Скрывает меню и столбцы другого варианта.
    void setMode(Mode mode);
    Mode mode() const { return m_mode; }
    // Окно внутри другого окна («Диски и резервные копии»): дочерний виджет, свою геометрию не хранит.
    void setEmbedded();
    // Действие по отмеченным хостам без окон подтверждения (их показывают кнопки):
    // scan, create {name, comment, targets}, restore {reboot, logout}, delete, backup {directory, skip_cache},
    // deploy {archive, user, mode, force, logout}, skel {archive, mode}. false - нечего запускать.
    bool runAction(const QString &action, const QJsonObject &options = {});

    DeviceTreeView *tree() const { return m_tree; }
    QPushButton *scanButton() const { return m_scanButton; }
    // Кнопки-меню «Снимки» и «Папки пользователей» и их пункты.
    QPushButton *snapshotsMenuButton() const { return m_snapshotsButton; }
    QPushButton *profilesMenuButton() const { return m_profilesButton; }
    QAction *createAction() const { return m_createAction; }
    QAction *restoreAction() const { return m_restoreAction; }
    QAction *deleteAction() const { return m_deleteAction; }
    QAction *rebootAction() const { return m_rebootAction; }
    QAction *logoutAction() const { return m_logoutAction; }
    QAction *backupAction() const { return m_backupAction; }
    QAction *deployAction() const { return m_deployAction; }
    QPushButton *abortButton() const { return m_abortButton; }
    QString archiveDirectory() const { return m_archiveDir; }
    void setArchiveDirectory(const QString &directory) { m_archiveDir = directory; }
    // Пользователи, чьи папки сохраняются: "*" - все, иначе имя.
    QString userChoice(const QString &iid) const { return m_userChoices.value(iid, QStringLiteral("*")); }
    void setUserChoice(const QString &iid, const QString &user);
    // Окно развёртывания для отмеченных хостов (не модальное, без родителя - для снимков руководства).
    ProfileDeployDialog *createDeployDialog(QWidget *parent);
    QProgressBar *progress() const { return m_progress; }
    QPlainTextEdit *log() const { return m_log; }
    QLabel *status() const { return m_status; }
    bool isRunning() const { return m_running; }
    QString runId() const { return m_runId; }
    QString hostState(const QString &iid) const { return m_hosts.value(iid).state; }
    QStringList snapshotIds(const QString &iid, const QString &target) const;
    QString choice(const QString &iid, const QString &target) const;
    void setChoice(const QString &iid, const QString &target, const QString &id);
    // Выбрать у отмеченных хостов снимок цели с тем же именем, что у хоста iid; число хостов.
    int chooseSameEverywhere(const QString &iid, const QString &target);
    QStandardItem *cell(const QString &iid, int column) const;
    // Пункты выбора снимка ячейки: (id, подпись), первый - «не выбран».
    QList<QPair<QString, QString>> choicesFor(const QString &iid, const QString &target) const;
    QList<QPair<QString, QString>> userChoicesFor(const QString &iid) const;

public slots:
    void reject() override;

protected:
    void closeEvent(QCloseEvent *event) override;

private:
    void buildUi();
    void buildColumns();
    void restoreState();
    void saveState();
    bool confirmClose();
    void shutdownRun();

    QStringList checkedIids() const;
    QJsonArray choiceItems() const;
    void updateButtons();
    void setRunning(bool running);
    void updateRow(const QString &iid);
    void updateProgress();
    void applyHost(const QJsonObject &item);
    void applyScan(SnapshotHost &host, const QJsonObject &scan);
    void onFinished(const QJsonObject &data);
    void showCellMenu(const QPoint &pos);
    void createClicked();
    void restoreClicked();
    void deleteClicked();
    void backupClicked();
    void deployClicked();
    void abortRun();
    QString iidOf(const QStandardItem *item) const;
    QString hostName(const QString &iid) const;
    static QString targetOfColumn(int column);
    static QString snapshotLabel(const SnapshotEntry &entry);

    CoreConnection *m_connection;
    QSettings *m_settings = nullptr;
    DeviceTreeView *m_tree = nullptr;
    QLineEdit *m_search = nullptr;
    QSplitter *m_splitter = nullptr;
    QPushButton *m_scanButton = nullptr;
    QPushButton *m_snapshotsButton = nullptr;
    QPushButton *m_profilesButton = nullptr;
    QPushButton *m_abortButton = nullptr;
    QAction *m_createAction = nullptr;
    QAction *m_restoreAction = nullptr;
    QAction *m_deleteAction = nullptr;
    QAction *m_rebootAction = nullptr;
    QAction *m_logoutAction = nullptr;
    QAction *m_backupAction = nullptr;
    QAction *m_deployAction = nullptr;
    QProgressBar *m_progress = nullptr;
    QLabel *m_status = nullptr;
    QWidget *m_buttonBox = nullptr;
    QPlainTextEdit *m_log = nullptr;

    QHash<QString, SnapshotHost> m_hosts;
    QHash<QString, QHash<QString, QString>> m_choices;
    QHash<QString, QString> m_names;
    QHash<QString, QString> m_userChoices;
    QString m_archiveDir;
    bool m_skipCache = true;
    QStringList m_runHosts;
    QString m_runId;
    QString m_runAction;
    bool m_running = false;
    bool m_syncing = false;
    bool m_closing = false;
    bool m_embedded = false;
    Mode m_mode = AllMode;
    QStringList m_createTargets{QStringLiteral("root")};
};

} // namespace dno
