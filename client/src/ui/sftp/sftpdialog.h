#pragma once

// Окно «Обмен файлами» (SFTP-командер): локальная и удалённая панели, встроенный
// терминал, журнал и строка состояния с ходом операции. Подключение, листинг и
// операции выполняет ядро (/sftp/sessions), итоги приходят событиями sftp.*.

#include <QDialog>
#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QPair>
#include <QPointer>

#include <functional>

class QAction;
class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QProgressBar;
class QPushButton;
class QSplitter;
class QStandardItem;
class QStatusBar;
class QVBoxLayout;

namespace dno {

class CoreConnection;
class FilePanel;
class RemoteTerminalWidget;

// Права доступа удалённого файла: восьмеричное значение и флажки rwx; при сведениях о владельце
// (setOwnership) - ещё владелец и группа.
class RemoteFileInfoDialog : public QDialog
{
    Q_OBJECT

public:
    RemoteFileInfoDialog(const QString &path, int mode, QWidget *parent = nullptr);
    int mode() const;
    QLineEdit *octalEdit() const { return m_octal; }
    QCheckBox *check(int role, int permission) const { return m_checks[role * 3 + permission]; }

    // Атрибуты из события sftp.finished (uid, gid, owner, group, users, groups): добавляет
    // раздел «Владелец». Без вызова диалог остаётся одними правами.
    void setOwnership(const QJsonObject &attributes);
    QComboBox *ownerCombo() const { return m_owner; }
    QComboBox *groupCombo() const { return m_group; }
    // Новое значение, только если оно отличается от исходного; иначе пустая строка.
    QString changedOwner() const;
    QString changedGroup() const;

private:
    void onCheckChanged();
    void onOctalEdited(const QString &text);

    QVBoxLayout *m_layout = nullptr;
    QLineEdit *m_octal;
    QCheckBox *m_checks[9];
    QComboBox *m_owner = nullptr;
    QComboBox *m_group = nullptr;
    QString m_ownerBase;
    QString m_groupBase;
    bool m_syncing = false;
};

class SftpDialog : public QDialog
{
    Q_OBJECT

public:
    // host - запись дерева (iid, name, host).
    SftpDialog(CoreConnection *connection, const QJsonObject &host, QWidget *parent = nullptr);
    ~SftpDialog() override;

    using ListCallback = std::function<void(bool ok, bool cancelled, const QString &path, const QJsonArray &entries,
                                            const QString &error)>;

    // Событие ядра sftp.* или terminal.*.
    void handleEvent(const QString &type, const QJsonObject &data);
    // Связь с ядром потеряна: сеанс ядра закрыт вместе с потоком событий.
    void connectionLost();

    bool isClosing() const { return m_closing; }
    bool isConnected() const { return m_connected; }
    bool connecting() const { return m_connecting; }
    QString sessionId() const { return m_dragId; }
    QString coreSession() const { return m_coreSession; }
    bool operationRunning() const { return !m_opId.isEmpty(); }
    // Запрет наложения операций: во время операции или подключения - сообщение.
    bool operationBusy();
    void logOperation(const QString &message);

    void listDirectory(FilePanel *panel, const QString &path, ListCallback callback);
    void transferItems(FilePanel *source, const QList<QStandardItem *> &items);
    void startTransfer(const QJsonArray &items, bool upload, bool local);
    void transferDrop(const QJsonArray &items, const QString &destination, bool upload);
    void uploadExternalToRemote(const QStringList &paths, const QString &remoteDir);
    void deleteLocalItems(const QList<QStandardItem *> &items);
    void deleteRemoteItems(const QList<QStandardItem *> &items);
    // extra - дополнительные поля операции (owner, group для chown).
    void runFileAction(bool remote, const QString &operation, const QList<QPair<QString, QString>> &paths, int mode = 0644,
                       const QJsonObject &extra = {});
    void runArchive(const QString &operation, bool remote, const QString &path, const QString &archive);
    void previewRemoteFile(QStandardItem *item);
    void showRemoteInfo(QStandardItem *item);
    void showLocalInfo(QStandardItem *item);
    void reconnectToRemote();
    void cancelTransfer();

    FilePanel *localPanel() const { return m_local; }
    FilePanel *remotePanel() const { return m_remote; }
    FilePanel *activePanel() const;
    RemoteTerminalWidget *terminalWidget() const { return m_terminal; }
    QAction *terminalAction() const { return m_terminalAction; }
    QPlainTextEdit *logEdit() const { return m_log; }
    QLabel *statusLabel() const { return m_statusLabel; }
    QLabel *opLabel() const { return m_opLabel; }
    QProgressBar *progressBar() const { return m_progress; }
    QPushButton *cancelButton() const { return m_cancelButton; }
    QPushButton *reconnectButton() const { return m_reconnectButton; }
    QSplitter *splitter() const { return m_splitter; }
    CoreConnection *connection() const { return m_connection; }

public slots:
    void done(int result) override;

protected:
    void closeEvent(QCloseEvent *event) override;
    void reject() override;

private:
    void buildUi();
    void setupStatusBar(QVBoxLayout *layout);
    void setupShortcuts();
    void setActivePanel(FilePanel *panel);
    void connectAsync();
    void onConnected(const QString &home);
    void onConnectionError(const QString &title, const QString &message);
    void onTerminalToggled(bool checked);
    void onRemotePathChanged(const QString &path);
    void onTerminalCwdChanged(const QString &target);
    void queueTransfer(const QList<QStandardItem *> &items, const QString &sourceBase, const QString &destinationBase,
                       bool upload);
    bool confirmDelete(const QList<QStandardItem *> &items);
    void startOperation(const QString &kind, const QJsonObject &options, const QString &badge, const QString &description);
    void onProgress(int percent, const QString &message);
    void resolveConflict(const QJsonObject &data);
    void onOperationFinished(const QJsonObject &data);
    void resetOperationUi();
    void editRemoteAttributes(const QString &path, const QJsonObject &attributes);
    void closeCoreSession();
    QString sessionPath(const QString &tail = QString()) const;

    CoreConnection *m_connection;
    QJsonObject m_host;
    QString m_title;
    // Идентификатор окна для перетаскивания между панелями и номер сеанса ядра.
    QString m_dragId;
    QString m_coreSession;
    int m_sessionCounter = 0;
    bool m_connected = false;
    bool m_connecting = false;
    bool m_closing = false;
    bool m_localListed = false;
    QString m_opId;
    QString m_opKind;
    QString m_opOperation;
    QString m_opPath;
    // Права, которые применяются после успешной смены владельца (смена владельца может сбросить биты).
    QString m_pendingModePath;
    int m_pendingMode = -1;
    QPointer<FilePanel> m_active;
    FilePanel *m_local = nullptr;
    FilePanel *m_remote = nullptr;
    QSplitter *m_splitter = nullptr;
    QSplitter *m_panes = nullptr;
    RemoteTerminalWidget *m_terminal = nullptr;
    QAction *m_terminalAction = nullptr;
    QPlainTextEdit *m_log = nullptr;
    QStatusBar *m_statusBar = nullptr;
    QLabel *m_opLabel = nullptr;
    QLabel *m_statusLabel = nullptr;
    QProgressBar *m_progress = nullptr;
    QPushButton *m_cancelButton = nullptr;
    QPushButton *m_reconnectButton = nullptr;
};

} // namespace dno
