#pragma once

// Окно «Настройки Veyon» (Настройки > Удалённое управление > Настройки Veyon): вкладки
// Подключение (способ связи с хостами, WebAPI и служба Veyon), Ключи, Диагностика, Установка. Данные и операции - через ядро (veyon-cli на
// этой машине); запись в Veyon требует прав администратора, запрос авторизации
// показывает система.

#include <QDialog>
#include <QJsonObject>
#include <QWidget>

#include <functional>

class QCheckBox;
class QComboBox;
class QDialogButtonBox;
class QGroupBox;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QProgressBar;
class QPushButton;
class QSlider;
class QSpinBox;
class QTabWidget;
class QTableWidget;

namespace dno {

class CoreConnection;
class ThumbnailConnectionWidget;

class VeyonConfigWidget : public QWidget
{
    Q_OBJECT

public:
    explicit VeyonConfigWidget(CoreConnection *connection, QWidget *parent = nullptr);

    // Номера вкладок окна.
    enum Page { PageConnection = 0, PageKeys = 1, PageDiagnostics = 2, PageInstall = 3 };

    // Вкладка «Подключение» с фокусом на лимите соединений WebAPI.
    void showWebApiSection();
    // Сохранить адрес WebAPI и активный ключ; done(успех) - по ответу ядра.
    void save(const std::function<void(bool, const QString &)> &done);
    // Черновик мастера: настройки программы не пишутся в settings.json, а копятся в окне
    // (draftSettings); операции с ключами, WebAPI и службой Veyon выполняются сразу.
    void setDraftMode(bool draft) { m_draft = draft; }
    bool draftMode() const { return m_draft; }
    // key_name, webapi_url, transport, webapi_connection_limit, server_port.
    QJsonObject draftSettings() const;
    // Veyon настроен: загружен список ключей и в нём есть активный ключ.
    bool isConfigured() const;
    bool isLoaded() const { return m_loaded; }

    QTabWidget *tabs() const { return m_tabs; }
    QTableWidget *keysTable() const { return m_keysTable; }
    QComboBox *keyCombo() const { return m_keyCombo; }
    QCheckBox *webApiEnabled() const { return m_webapiEnabled; }
    QSpinBox *portSpin() const { return m_portSpin; }
    QLineEdit *webApiUrl() const { return m_webapiUrl; }
    QSlider *connLimitSlider() const { return m_connLimitSlider; }
    QLabel *connLimitValue() const { return m_connLimitValue; }
    QComboBox *transportCombo() const { return m_transportCombo; }
    QLabel *serviceStatus() const { return m_serviceStatus; }
    QGroupBox *webApiGroup() const { return m_webapiGroup; }
    QGroupBox *serviceGroup() const { return m_serviceGroup; }
    QLabel *authMethod() const { return m_authMethod; }
    QLabel *diagnosticsLabel() const { return m_diagLabel; }
    QPushButton *button(const QString &name) const;

    static int connLimitFromSlider(int value);
    static int sliderFromConnLimit(int limit);

signals:
    void loaded();
    // Операция ядра завершилась (для тестов): имя операции и успех.
    void operationFinished(const QString &op, bool ok);

private:
    QWidget *buildInstallTab();
    QWidget *buildKeysTab();
    QWidget *buildConnectionTab();
    QWidget *buildDiagnosticsTab();
    void setTabsEnabled(bool enabled);
    // WebAPI и службу Veyon используют только способы webapi и cli.
    bool transportUsesWebApi() const;
    void updateTransportView();
    void startLoader(bool blockUi);
    void finishLoading();
    void onLoaded(const QJsonObject &data);
    void updateAuthMethod(const QJsonValue &method);
    void applyServiceStatus(const QString &status);
    void setStatusText(const QString &text, const QString &color);
    void updateServiceStatus();
    // Операция ядра (POST /veyon/admin); done(успех, ошибка, нехватка прав).
    void runAdmin(const QJsonObject &body, const std::function<void(bool, const QString &, bool)> &done);
    void showOperationError(const QString &operation, const QString &error, bool permission);
    void serviceOperation(const QString &op, const QString &statusText);
    void askRestart(const QString &text);
    void reloadKeys();
    QString selectedKeyName() const;
    QString selectedKeyType() const;
    void setKeyButtonsEnabled(bool enabled);
    void onKeyOpDone(bool ok, const QString &operation, const QString &error, bool permission, bool reload = true);
    void onCreateKey();
    void onDeleteKey();
    void onExportKey();
    void onImportKey();
    void onExtractKey();
    void onChangeGroup();
    void onEnableKeyAuth();
    void runDiagnostics();

    CoreConnection *m_connection;
    QJsonObject m_settings;  // раздел veyon settings.json
    bool m_draft = false;
    bool m_loaded = false;
    int m_connLimitSetting = 0;

    QTabWidget *m_tabs = nullptr;
    QWidget *m_connectionTab = nullptr;
    QLabel *m_loadLabel = nullptr;
    QProgressBar *m_loadProgress = nullptr;

    QCheckBox *m_webapiEnabled = nullptr;
    QSpinBox *m_portSpin = nullptr;
    QPushButton *m_portButton = nullptr;
    QSlider *m_connLimitSlider = nullptr;
    QLabel *m_connLimitValue = nullptr;
    QPushButton *m_connLimitButton = nullptr;
    QLineEdit *m_webapiUrl = nullptr;
    QComboBox *m_transportCombo = nullptr;
    QLabel *m_transportHint = nullptr;
    QGroupBox *m_webapiGroup = nullptr;
    QGroupBox *m_serviceGroup = nullptr;
    QLabel *m_serviceStatus = nullptr;
    QPushButton *m_startButton = nullptr;
    QPushButton *m_stopButton = nullptr;
    QPushButton *m_restartButton = nullptr;
    QPushButton *m_registerButton = nullptr;
    QPushButton *m_unregisterButton = nullptr;

    QTableWidget *m_keysTable = nullptr;
    QPushButton *m_createKey = nullptr;
    QPushButton *m_deleteKey = nullptr;
    QPushButton *m_exportKey = nullptr;
    QPushButton *m_importKey = nullptr;
    QPushButton *m_extractKey = nullptr;
    QPushButton *m_groupKey = nullptr;
    QComboBox *m_keyCombo = nullptr;
    QLabel *m_authMethod = nullptr;
    QPushButton *m_enableKeyAuth = nullptr;

    QLabel *m_diagLabel = nullptr;

    QGroupBox *m_installGroup = nullptr;
    QGroupBox *m_windowsGroup = nullptr;
    QComboBox *m_packageCombo = nullptr;
    QPlainTextEdit *m_installLog = nullptr;
};

// Окно «Настройки Veyon»: вкладки виджета и вкладка «Миниатюры» (лимиты подключений миниатюр
// Veyon напрямую, группа thumbnails.veyon; в мастере её нет).
class VeyonSettingsDialog : public QDialog
{
    Q_OBJECT

public:
    explicit VeyonSettingsDialog(CoreConnection *connection, QWidget *parent = nullptr);
    VeyonConfigWidget *widget() const { return m_widget; }
    void showWebApiSection() { m_widget->showWebApiSection(); }
    void showThumbnailsTab();
    ThumbnailConnectionWidget *thumbnailsWidget() const { return m_thumbnails; }
    QLabel *thumbnailsHint() const { return m_thumbnailsHint; }

private:
    void onSave();
    void saveThumbnails();
    void updateThumbnailsHint();

    CoreConnection *m_connection;
    VeyonConfigWidget *m_widget;
    ThumbnailConnectionWidget *m_thumbnails = nullptr;
    QWidget *m_thumbnailsPage = nullptr;
    QLabel *m_thumbnailsHint = nullptr;
    bool m_thumbnailsLoaded = false;
    QPushButton *m_saveButton = nullptr;
    QPushButton *m_cancelButton = nullptr;
};

} // namespace dno
