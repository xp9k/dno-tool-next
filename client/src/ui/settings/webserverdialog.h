#pragma once

// «Веб-сервер управления»: статус и запуск, адрес и порт, пользователи, HTTPS (выпуск или
// свой сертификат), вход через LDAP, внешний URL и хранение заданий. Настройки и сервер -
// в ядре (`/web`, `/web/settings`, `/web/start|stop|restart`, событие `web.state`).

#include <QDialog>
#include <QJsonArray>
#include <QJsonObject>
#include <QStringList>

#include <functional>

class QCheckBox;
class QComboBox;
class QFormLayout;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QPushButton;
class QSlider;
class QSpinBox;
class QTabWidget;
class QTableWidget;
class QWidget;

namespace dno {

class CoreConnection;
class ThreadCountSlider;

class WebServerDialog : public QDialog
{
    Q_OBJECT

public:
    explicit WebServerDialog(CoreConnection *connection, QWidget *parent = nullptr);

    void handleEvent(const QString &type, const QJsonObject &data);
    // Кнопки вкладки «Дополнительно», открывающие окна главного окна.
    void setOpenGeneralSettings(std::function<void()> callback) { m_openGeneral = std::move(callback); }
    void setOpenThumbnailSettings(std::function<void()> callback) { m_openThumbnails = std::move(callback); }

    bool isLoaded() const { return m_loaded; }
    bool isBusy() const { return m_busy; }
    QLabel *statusLabel() const { return m_statusLabel; }
    // Порт занят: причина и кнопка «Использовать порт N».
    QLabel *conflictLabel() const { return m_conflictLabel; }
    QPushButton *usePortButton() const { return m_usePortButton; }
    void useSuggestedPort();
    QPushButton *toggleButton() const { return m_toggleButton; }
    QPushButton *openButton() const { return m_openButton; }
    QPushButton *saveButton() const { return m_saveButton; }
    QCheckBox *enabledCheck() const { return m_enabled; }
    QLineEdit *hostEdit() const { return m_host; }
    QSpinBox *portSpin() const { return m_port; }
    QTableWidget *usersTable() const { return m_users; }
    QComboBox *tlsModeCombo() const { return m_tlsMode; }
    QLabel *tlsInfo() const { return m_tlsInfo; }
    QCheckBox *ldapEnabled() const { return m_ldapEnabled; }
    QLabel *ldapResult() const { return m_ldapResult; }
    QTabWidget *tabs() const { return m_tabs; }
    void addUser(const QString &username, const QString &password);
    // Без окон сообщений (тесты): итог - сигнал и текст состояния.
    void setQuiet(bool quiet) { m_quiet = quiet; }
    void toggleServer();
    void save();

signals:
    void loaded();
    void operationFinished(bool ok, const QString &message);

private:
    void buildUi();
    QWidget *buildTlsTab();
    QWidget *buildLdapTab();
    QWidget *fileRow(QLineEdit *edit, const QString &title, bool refreshTls);
    void load();
    void applyDocument(const QJsonObject &document);
    void updateStatus(const QJsonObject &status);
    QJsonObject collectSettings() const;
    QJsonObject collectLdap() const;
    QJsonArray collectUsers() const;
    bool hasAccounts() const;
    void tlsModeChanged();
    void ldapModeChanged();
    void refreshTlsInfo();
    void generateTls(std::function<void(bool)> done);
    void exportTls();
    void testLdap();
    // Проверка HTTPS перед сохранением: выпустить недостающий сертификат, предупредить об истёкшем.
    void validateTls(std::function<void(bool)> done);
    void saveSettings(std::function<void(bool)> done);
    void runServer(const QString &action, const QString &successMessage);
    void setBusy(bool busy, const QString &text = QString());
    void message(bool error, const QString &title, const QString &text);

    CoreConnection *m_connection;
    bool m_loaded = false;
    bool m_busy = false;
    bool m_quiet = false;
    bool m_running = false;
    int m_suggestedPort = 0;
    QString m_url;
    QString m_tlsCertPath;
    std::function<void()> m_openGeneral;
    std::function<void()> m_openThumbnails;
    const QList<int> m_ttlSteps = {0, 10, 30, 60, 180, 360, 720, 1440};
    const QStringList m_ttlLabels;

    QLabel *m_conflictLabel = nullptr;
    QPushButton *m_usePortButton = nullptr;
    QPushButton *m_closeButton = nullptr;
    QLabel *m_statusLabel;
    QPushButton *m_toggleButton;
    QPushButton *m_openButton;
    QTabWidget *m_tabs;
    QCheckBox *m_enabled;
    QLineEdit *m_host;
    QSpinBox *m_port;
    QTableWidget *m_users;
    QLineEdit *m_publicUrl;
    QSlider *m_ttlSlider;
    QLabel *m_ttlLabel;
    QComboBox *m_tlsMode;
    QPlainTextEdit *m_tlsNames;
    QPushButton *m_tlsGenerate;
    QLineEdit *m_tlsCert;
    QLineEdit *m_tlsKey;
    QWidget *m_tlsCertRow;
    QWidget *m_tlsKeyRow;
    QLabel *m_tlsInfo;
    QPushButton *m_tlsExport;
    QFormLayout *m_tlsForm;
    QCheckBox *m_ldapEnabled;
    QLineEdit *m_ldapServers;
    QCheckBox *m_ldapStartTls;
    QCheckBox *m_ldapVerify;
    QLineEdit *m_ldapCa;
    QWidget *m_ldapCaRow;
    QComboBox *m_ldapMode;
    QLineEdit *m_ldapTemplate;
    QLineEdit *m_ldapBindDn;
    QLineEdit *m_ldapBindPassword;
    QLineEdit *m_ldapBaseDn;
    QLineEdit *m_ldapFilter;
    QLineEdit *m_ldapGroup;
    QCheckBox *m_ldapNested;
    QSpinBox *m_ldapTimeout;
    QSpinBox *m_ldapCache;
    QFormLayout *m_ldapForm;
    QWidget *m_ldapTab;
    QLineEdit *m_ldapTestUser;
    QLineEdit *m_ldapTestPassword;
    QPushButton *m_ldapTest;
    QLabel *m_ldapResult;
    QPushButton *m_saveButton;
};

} // namespace dno
