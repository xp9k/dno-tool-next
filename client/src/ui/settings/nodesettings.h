#pragma once

// «Ноды (федерация)»: эта нода (ключ доступа, отпечаток, порт и приём подключений), таблица
// нод (имя, адрес, порт, отпечаток, отображение, статус проверки), добавление по ключу доступа
// или служебным ключом, смена ключа, удаление и проверка связи. Служебное меню (Ctrl+Alt+Shift):
// очистка, блокировка и разблокировка ноды, служебный ключ, снятие блокировки этой копии.
// Записи, ключи и сервер ноды - в ядре (`/nodes`, `/nodes/access-key`, `/nodes/settings`).

#include <QDialog>
#include <QHash>
#include <QJsonObject>
#include <QStringList>

#include <functional>

class QCheckBox;
class QLabel;
class QLineEdit;
class QMenu;
class QPushButton;
class QSpinBox;
class QTableWidget;

namespace dno {

class CoreConnection;

class NodeSettingsDialog : public QDialog
{
    Q_OBJECT

public:
    explicit NodeSettingsDialog(CoreConnection *connection, QWidget *parent = nullptr);

    // Отпечаток открытого ключа из ключа доступа; пусто и error - ключ не распознан.
    static QString accessKeyFingerprint(const QString &text, QString *error = nullptr);
    // Сведения о последнем обмене с нодой (подсказка колонки «Статус»).
    static QString diagnosticText(const QJsonObject &state);

    bool isLoaded() const { return m_loaded; }
    QTableWidget *table() const { return m_table; }
    QLineEdit *accessKeyEdit() const { return m_accessKey; }
    QLabel *fingerprintLabel() const { return m_fingerprint; }
    QLabel *checkStatus() const { return m_checkStatus; }
    QLabel *banLabel() const { return m_banLabel; }
    // Порт сервера ноды занят: причина и кнопка «Использовать порт N».
    QLabel *serverErrorLabel() const { return m_serverError; }
    QPushButton *usePortButton() const { return m_usePortButton; }
    void useSuggestedPort();
    QSpinBox *portSpin() const { return m_port; }
    QCheckBox *listenCheck() const { return m_listen; }
    QPushButton *serviceButton() const { return m_serviceButton; }
    QPushButton *checkButton() const { return m_checkButton; }
    QPushButton *copyButton() const { return m_copyButton; }
    // Без окон сообщений (тесты): итог - сигнал operationFinished.
    void setQuiet(bool quiet) { m_quiet = quiet; }
    // Действия кнопок (открыты для тестов).
    void addNode(const QString &name, const QString &host, int port, const QString &accessKey);
    void checkNodes();
    void save();
    void applyListen();

signals:
    void loaded();
    void operationFinished(bool ok, const QString &message);

protected:
    void keyPressEvent(QKeyEvent *event) override;

private:
    void buildUi();
    void load();
    void applyDocument(const QJsonObject &document);
    void showServerState(const QJsonObject &server);
    void refreshState();
    void addRow(const QJsonObject &node);
    int rowOf(const QString &iid) const;
    QString selectedIid(QString *host = nullptr) const;
    void showAddDialog();
    void startMasterProbe(const QString &name, const QString &host, int port);
    void createNode(const QJsonObject &body);
    void changeKey();
    void deleteNodes();
    void checkNext();
    void saveSilent(const std::function<void(bool)> &done);
    void fillServiceMenu(QMenu *menu);
    bool confirmWipe(const QString &host);
    void remoteAction(const QString &action);
    QString promptMasterKey();
    void importMasterKey();
    void removeMasterKey();
    void liftBan();
    void toggleKey(bool shown);
    void copyAccessKey();
    void regenerateKey();
    void report(bool ok, const QString &message, bool critical = false);

    CoreConnection *m_connection;
    bool m_loaded = false;
    bool m_quiet = false;
    bool m_masterSupported = false;
    bool m_masterLoaded = false;
    bool m_banned = false;
    bool m_probeBusy = false;
    bool m_remoteBusy = false;
    bool m_serverPending = false;
    int m_suggestedPort = 0;
    QStringList m_checkQueue;
    QHash<QString, QJsonObject> m_diagnostics;

    QLabel *m_serverError = nullptr;
    QPushButton *m_usePortButton = nullptr;
    QLabel *m_banLabel = nullptr;
    QLineEdit *m_accessKey = nullptr;
    QPushButton *m_showKeyButton = nullptr;
    QPushButton *m_copyButton = nullptr;
    QLabel *m_fingerprint = nullptr;
    QSpinBox *m_port = nullptr;
    QCheckBox *m_listen = nullptr;
    QPushButton *m_regenButton = nullptr;
    QPushButton *m_applyListenButton = nullptr;
    QTableWidget *m_table = nullptr;
    QPushButton *m_addButton = nullptr;
    QPushButton *m_deleteButton = nullptr;
    QPushButton *m_changeKeyButton = nullptr;
    QPushButton *m_checkButton = nullptr;
    QLabel *m_checkStatus = nullptr;
    QPushButton *m_serviceButton = nullptr;
    QPushButton *m_saveButton = nullptr;
    QPushButton *m_closeButton = nullptr;
};

} // namespace dno
