#pragma once

#include <QDialog>
#include <QJsonObject>

class QCheckBox;
class QComboBox;
class QDoubleSpinBox;
class QFrame;
class QGroupBox;
class QLabel;
class QPushButton;
class QSpinBox;
class QTabWidget;

namespace dno {

class CoreData;
class CredentialSelector;
class DaemonTab;
class SshKeysWidget;
class StorageTab;
class ThreadCountSlider;

// Окно «Настройки ядра» (пункт «Настройки > Ядро…»): все настройки ядра в одном месте. Над вкладками - плашка с тем,
// к какому ядру и каким данным подключена программа (служба или своё ядро, системные или пользовательские данные):
// настройки действуют именно на них. Вкладки: «Состояние» (служба ядра), «Хранение данных», «SSH», «Ключи SSH»
// (ключи, которыми ядро входит на хосты), «Ключ TLS» (им ядро подтверждает себя kmsvnc, DNO Recovery и
// установщику ISO), «Сеть и ресурсы» (пинг и размеры всех пулов службы), «Серверы и интеграции» (кнопки открытия окон
// Veyon, VNC, миниатюр, веб-сервера и нод), «Recovery» (папки образов и приём подключений DNO Recovery). Действия
// «Состояния», «Хранения», ключей и «Recovery» выполняются сразу кнопками вкладок, поля SSH и «Сети и ресурсов»
// сохраняются общей кнопкой «Сохранить».
class CoreSettingsDialog : public QDialog
{
    Q_OBJECT

public:
    enum Page { PageState, PageStorage, PageSsh, PageKeys, PageTls, PageResources, PageServers, PageRecovery };

    explicit CoreSettingsDialog(CoreData *data, QWidget *parent = nullptr);

    // Изменения для PATCH /settings из текущих значений окна (SSH, сеть, потоки заданий, журнал).
    QJsonObject settingsPatch() const;
    QString selectedDefaultCredential() const;
    void save();

    QTabWidget *tabs() const { return m_tabs; }
    QSpinBox *portSpin() const { return m_port; }
    QSpinBox *pingIntervalSpin() const { return m_pingInterval; }
    ThreadCountSlider *threadSlider() const { return m_threads; }
    ThreadCountSlider *commandThreadSlider() const { return m_commandThreads; }
    ThreadCountSlider *thumbnailThreadSlider() const { return m_thumbnailThreads; }
    ThreadCountSlider *webThreadSlider() const { return m_webThreads; }
    ThreadCountSlider *cameraThreadSlider() const { return m_cameraThreads; }
    QComboBox *logLevelCombo() const { return m_logLevel; }
    QComboBox *journalLevelCombo() const { return m_journalLevel; }
    QSpinBox *repeatLimitSpin() const { return m_repeatLimit; }
    SshKeysWidget *keysWidget() const { return m_keys; }
    QPushButton *saveButton() const { return m_saveButton; }
    StorageTab *storageTab() const { return m_storageTab; }
    DaemonTab *daemonTab() const { return m_daemonTab; }
    // Потоки миниатюр, веба и камер приходят отдельными запросами; до их ответа поля недоступны.
    bool resourcesLoaded() const { return m_thumbnailsLoaded && m_webLoaded && m_camerasLoaded; }

signals:
    void saved();
    void resourcesReady();
    // Кнопки вкладки «Серверы и интеграции».
    void veyonRequested();
    void vncRequested();
    void thumbnailsRequested();
    void webServerRequested();
    void nodesRequested();

private:
    QWidget *buildSshPage(const QJsonObject &ssh);
    QWidget *buildResourcesPage(const QJsonObject &network, const QJsonObject &execution, const QJsonObject &log);
    // Значения группы «Журнал ядра» из раздела log настроек.
    void applyLogSettings(const QJsonObject &log);
    QWidget *buildServersPage();
    void loadResources();
    void resourceLoaded();
    // Пользователь службы без прав администратора: размеры пулов принадлежат службе, поля только для просмотра.
    void applyMachineRights();
    void finishSave();
    void updateBanner();
    // Значения SSH и сети из настроек ядра; окно, открытое до подключения, получает их, когда настройки пришли.
    void applySettings();
    void updateSaveEnabled();

    CoreData *m_data;
    QTabWidget *m_tabs;
    StorageTab *m_storageTab = nullptr;
    DaemonTab *m_daemonTab = nullptr;
    SshKeysWidget *m_keys = nullptr;
    CredentialSelector *m_credential = nullptr;
    QSpinBox *m_port = nullptr;
    QCheckBox *m_strict = nullptr;
    QSpinBox *m_commandTimeout = nullptr;
    QSpinBox *m_connectTimeout = nullptr;
    QComboBox *m_locale = nullptr;
    ThreadCountSlider *m_threads = nullptr;
    ThreadCountSlider *m_commandThreads = nullptr;
    ThreadCountSlider *m_thumbnailThreads = nullptr;
    ThreadCountSlider *m_webThreads = nullptr;
    ThreadCountSlider *m_cameraThreads = nullptr;
    QSpinBox *m_pingInterval = nullptr;
    QDoubleSpinBox *m_pingTimeout = nullptr;
    QGroupBox *m_logBox = nullptr;
    QComboBox *m_logLevel = nullptr;
    QComboBox *m_journalLevel = nullptr;
    QSpinBox *m_repeatLimit = nullptr;
    QPushButton *m_saveButton = nullptr;
    QFrame *m_banner = nullptr;
    QGroupBox *m_resourcesBox = nullptr;
    QLabel *m_bannerTitle = nullptr;
    QLabel *m_bannerDetail = nullptr;
    // Значения, пришедшие от ядра отдельными запросами (для отправки только изменённого).
    int m_thumbnailThreadsInitial = 0;
    int m_webThreadsInitial = 0;
    int m_cameraThreadsInitial = 0;
    bool m_settingsApplied = false;
    bool m_credentialEdited = false;
    bool m_thumbnailsLoaded = false;
    bool m_webLoaded = false;
    bool m_camerasLoaded = false;
};

} // namespace dno
