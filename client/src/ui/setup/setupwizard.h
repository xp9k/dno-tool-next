#pragma once

// Мастер настройки: дерево шагов слева, страница шага справа, «Отмена», «Назад»,
// «Далее», «Готово». Шаги работают с черновиком (хосты, задачи, учётные данные,
// настройки Veyon и VNC); на «Готово» ядро записывает его целиком (POST /setup/commit), если
// с открытия мастера настройки подключения и списки не менялись. Создание ключей и
// операции со службами применяются сразу.

#include <QDialog>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QPointer>
#include <QSet>
#include <QStringList>

class QButtonGroup;
class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QRadioButton;
class QSpinBox;
class QStackedWidget;
class QToolButton;
class QTreeWidget;
class QTreeWidgetItem;

namespace dno {

class CredentialSelector;
class CoreConnection;
class CoreData;
class DeviceTreeView;
class SshKeysWidget;
class TlsKeyBox;
class VeyonConfigWidget;
class VncConfigWidget;
class WizardInstallPage;
class WizardPackagesPage;
class WizardPreparePage;

// Сервис мастера: ключ, подпись, текст галочки на шаге «Начало».
struct WizardService {
    QString key;
    QString label;
    QString introText;
};
QList<WizardService> wizardServices();

// Шаг мастера: идентификатор, пункт навигации, заголовок страницы, иконка, группа и сервис.
struct WizardStep {
    QString sid;
    QString navTitle;
    QString pageTitle;
    QString iconKey;
    QString group;            // пусто, local или remote
    QString requiresService;  // пусто - шаг есть всегда
};
QList<WizardStep> wizardSteps();
// Шаги, которые есть при выбранных сервисах; шаг «Миграция» - только при найденных данных прежней версии.
QStringList activeWizardSteps(const QHash<QString, bool> &services, bool legacyData = false);

// Общее состояние шагов: страницы пишут сюда при уходе со страницы.
struct WizardContext {
    QString mode = QStringLiteral("fresh");  // fresh или existing
    bool legacyData = false;                 // найдены данные прежней версии: первый шаг - «Миграция»
    bool migrated = false;                   // перенос на шаге «Миграция» выполнен
    QHash<QString, bool> services;
    QString vncServer = QStringLiteral("kmsvnc");
    QJsonObject baseline;  // снимок ядра при открытии (/setup/snapshot)
    QString defaultCredentialIid;
    QJsonArray hosts;     // дерево в формате API
    QJsonArray commands;  // дерево задач
    bool commandsLoaded = false;
    QString sshPublicKey;
    QString sshPrivateKeyPath;
    QString sshKeyError;
    QJsonObject veyonSettings;
    QString veyonKeyName;
    QString vncPassword;
    int vncPort = 5900;
    // Вход по паролю у kmsvnc для сторонних клиентов (ядро входит по TLS без пароля).
    bool vncPasswordLogin = true;
    // Удалённые шаги.
    QJsonObject prepare;                        // план подготовки (формат POST /setup/install)
    QStringList packages;                       // пакеты шага «Пакеты»
    QHash<QString, QString> credentialAssignments;  // подготовленный хост -> учётные данные «после» ("" - по умолчанию)
    QJsonObject installPrepare;                 // план подготовки последней установки
    bool installRan = false;
};

// Страница шага: показ, сбор в контекст, проверка перед уходом, строка сводки.
class WizardPage : public QWidget
{
    Q_OBJECT

public:
    using QWidget::QWidget;
    virtual void onEnter(WizardContext &) {}
    virtual void collect(WizardContext &) {}
    // Пустой текст и true - можно идти; текст и true - предупреждение; false - нельзя.
    virtual QPair<bool, QString> validate(WizardContext &) { return {true, QString()}; }
    virtual QString summaryHtml(const WizardContext &) const { return {}; }
};

// Серая многострочная подсказка вверху страницы.
QLabel *wizardHint(const QString &text);

class WizardHostsPage : public WizardPage
{
    Q_OBJECT

public:
    WizardHostsPage(CoreConnection *connection, CoreData *data, QWidget *parent = nullptr);
    void onEnter(WizardContext &ctx) override;
    void collect(WizardContext &ctx) override;
    QString summaryHtml(const WizardContext &ctx) const override;

    void setData(const QJsonArray &tree);
    QJsonArray hostsData() const;
    int countHosts() const;
    static int countHostsIn(const QJsonArray &tree);
    DeviceTreeView *tree() const { return m_tree; }
    CredentialSelector *credentialSelector() const { return m_credential; }
    QPushButton *scanButton() const { return m_scan; }
    QPushButton *addHostButton() const { return m_addHost; }
    QPushButton *addRangeButton() const { return m_addRange; }
    QPushButton *addFolderButton() const { return m_addFolder; }
    QPushButton *clearButton() const { return m_clear; }
    QToolButton *helpButton() const { return m_help; }
    // Импорт отмеченных хостов сканера в выделенную папку (иначе в корень).
    void importDevices(const QList<QJsonObject> &devices);

private:
    void showCredentialsHelp();
    void openScanner();
    void addHost(const QStringList &folder);
    void addRange(const QStringList &folder);
    void editHost(const QString &iid);
    void clearHosts();

    CoreConnection *m_connection;
    CoreData *m_data;
    CredentialSelector *m_credential;
    QToolButton *m_help;
    QPushButton *m_scan;
    QPushButton *m_addHost;
    QPushButton *m_addRange;
    QPushButton *m_addFolder;
    QPushButton *m_clear;
    DeviceTreeView *m_tree;
};

class WizardCommandsPage : public WizardPage
{
    Q_OBJECT

public:
    WizardCommandsPage(CoreConnection *connection, QWidget *parent = nullptr);
    void collect(WizardContext &ctx) override;
    QString summaryHtml(const WizardContext &ctx) const override;

    void setData(const QJsonArray &commands);
    QJsonArray commands() const { return m_commands; }
    bool loaded() const { return m_loaded; }
    int tasksCount() const;
    static int countTasks(const QJsonArray &tree);
    QTreeWidget *tree() const { return m_tree; }
    QPushButton *serverButton() const { return m_server; }
    QPushButton *fileButton() const { return m_file; }
    QPushButton *clearButton() const { return m_clear; }
    // Импорт содержимого файла задач в черновик: превью, режим, конфликты (открыто для тестов).
    void importContent(const QString &content, const QString &source);

private:
    void loadFromServer();
    void loadFromFile();
    void refreshTree();
    void clearCommands();

    CoreConnection *m_connection;
    QJsonArray m_commands;
    bool m_loaded = false;
    QTreeWidget *m_tree;
    QPushButton *m_server;
    QPushButton *m_file;
    QPushButton *m_clear;
};

class WizardSshPage : public WizardPage
{
    Q_OBJECT

public:
    WizardSshPage(CoreConnection *connection, QWidget *parent = nullptr);
    void onEnter(WizardContext &ctx) override;
    void collect(WizardContext &ctx) override;
    QPair<bool, QString> validate(WizardContext &ctx) override;
    QString summaryHtml(const WizardContext &ctx) const override;
    SshKeysWidget *keysWidget() const { return m_keys; }
    // Имя выбранной пары (пусто - ключ по умолчанию).
    QString selectedKeyName() const;

private:
    CoreConnection *m_connection;
    SshKeysWidget *m_keys;
};

// Шаг «Ключ TLS»: ключ, которым ядро подтверждает себя kmsvnc, DNO Recovery и установщику ISO. Есть всегда:
// выбрать ключ надо до шага «Установка», kmsvnc получает его при установке. Смена применяется сразу.
class WizardTlsPage : public WizardPage
{
    Q_OBJECT

public:
    WizardTlsPage(CoreConnection *connection, QWidget *parent = nullptr);
    void onEnter(WizardContext &ctx) override;
    QString summaryHtml(const WizardContext &ctx) const override;
    TlsKeyBox *keyBox() const { return m_box; }

private:
    TlsKeyBox *m_box;
};

class WizardVeyonPage : public WizardPage
{
    Q_OBJECT

public:
    WizardVeyonPage(CoreConnection *connection, QWidget *parent = nullptr);
    void onEnter(WizardContext &ctx) override;
    void collect(WizardContext &ctx) override;
    QPair<bool, QString> validate(WizardContext &ctx) override;
    QString summaryHtml(const WizardContext &ctx) const override;
    VeyonConfigWidget *configWidget() const { return m_widget; }

private:
    CoreConnection *m_connection;
    VeyonConfigWidget *m_widget = nullptr;
};

class WizardVncPage : public WizardPage
{
    Q_OBJECT

public:
    WizardVncPage(QWidget *parent = nullptr);
    void onEnter(WizardContext &ctx) override;
    void collect(WizardContext &ctx) override;
    QPair<bool, QString> validate(WizardContext &ctx) override;
    QString summaryHtml(const WizardContext &ctx) const override;
    VncConfigWidget *configWidget() const { return m_widget; }

private:
    VncConfigWidget *m_widget = nullptr;
};

class MigrationWidget;

// Первый шаг при найденных данных прежней версии (dno-tool): перенос отмеченного в базу и удаление
// отмеченных файлов. Перенос выполняет переход дальше («Далее» или шаг в навигации), сразу и без отмены.
// Шаг «Агент»: сервер агентов ядра должен принимать подключения до установки (агент регистрируется
// сразу), здесь его включают и задают порт, адрес ядра и частоту отчётов агентов.
class WizardAgentPage : public WizardPage
{
    Q_OBJECT

public:
    WizardAgentPage(CoreConnection *connection, QWidget *parent = nullptr);
    void onEnter(WizardContext &ctx) override;
    QPair<bool, QString> validate(WizardContext &ctx) override;
    QString summaryHtml(const WizardContext &ctx) const override;
    QLabel *statusLabel() const { return m_status; }
    QPushButton *enableButton() const { return m_enable; }
    QSpinBox *intervalBox() const { return m_interval; }
    bool serverRunning() const { return m_running; }
    // Включить приём агентов с портом, адресом и частотой отчётов полей (PATCH /agents/settings).
    void enableServer();
    // Такт отчётов изменён в поле и ещё не сохранён.
    bool scheduleModified() const;

signals:
    void stateChanged();

private:
    void load();
    void apply(const QJsonObject &document);

    CoreConnection *m_connection;
    bool m_running = false;
    QLabel *m_status = nullptr;
    QPushButton *m_enable = nullptr;
    QSpinBox *m_port = nullptr;
    QLineEdit *m_address = nullptr;
    QSpinBox *m_interval = nullptr;
    // Сохранённые значения: поля, которые человек правит, перечитывание не перезаписывает.
    int m_savedInterval = 60;
};

class WizardMigrationPage : public WizardPage
{
    Q_OBJECT

public:
    WizardMigrationPage(CoreConnection *connection, QWidget *parent = nullptr);
    QString summaryHtml(const WizardContext &ctx) const override;
    MigrationWidget *migration() const { return m_widget; }
    // Отмечено, что переносить или удалять, и это ещё не выполнено.
    bool pending() const;
    void markDone() { m_dirty = false; }
    QPushButton *runButton() const { return m_run; }

signals:
    // «Перенести»: перенос без перехода на следующий шаг.
    void runRequested();

private:
    MigrationWidget *m_widget;
    QPushButton *m_run;
    bool m_dirty = true;
};

class SetupWizardDialog : public QDialog
{
    Q_OBJECT

public:
    SetupWizardDialog(CoreConnection *connection, CoreData *data, QWidget *parent = nullptr);

    WizardContext &context() { return m_ctx; }
    bool loaded() const { return m_loaded; }
    QString currentSid() const;
    QStringList activeSteps() const { return m_active; }
    // Переход на шаг без проверки текущего (снимки и тесты).
    void showStep(const QString &sid);
    void goNext();
    void goBack();
    void finish();
    WizardPage *page(const QString &sid) const;
    WizardMigrationPage *migrationPage() const { return m_migration; }
    WizardHostsPage *hostsPage() const { return m_hosts; }
    WizardCommandsPage *commandsPage() const { return m_commands; }
    WizardSshPage *sshPage() const { return m_ssh; }
    WizardTlsPage *tlsPage() const { return m_tls; }
    WizardVeyonPage *veyonPage() const { return m_veyon; }
    WizardVncPage *vncPage() const { return m_vnc; }
    WizardPreparePage *preparePage() const { return m_prepare; }
    WizardPackagesPage *packagesPage() const { return m_packages; }
    WizardInstallPage *installPage() const { return m_install; }
    QTreeWidget *navTree() const { return m_nav; }
    QLabel *titleLabel() const { return m_title; }
    QLabel *counterLabel() const { return m_counter; }
    QPushButton *backButton() const { return m_back; }
    QPushButton *nextButton() const { return m_next; }
    QPushButton *finishButton() const { return m_finish; }
    QPushButton *cancelButton() const { return m_cancel; }
    QRadioButton *freshRadio() const { return m_fresh; }
    QRadioButton *existingRadio() const { return m_existing; }
    QRadioButton *storageUserRadio() const { return m_storageUser; }
    QRadioButton *storageSystemRadio() const { return m_storageSystem; }
    QLabel *storageNote() const { return m_storageNote; }
    // Выбранное на шаге «Начало» место хранения: "user" или "system".
    QString selectedStorage() const;
    QCheckBox *serviceCheck(const QString &key) const { return m_serviceChecks.value(key); }
    QComboBox *vncServerCombo() const { return m_vncServerCombo; }
    QLabel *summaryLabel() const { return m_summary; }
    QRadioButton *saveRadio() const { return m_saveRadio; }
    QRadioButton *skipSaveRadio() const { return m_skipRadio; }
    CoreData *draftData() const { return m_draft; }

signals:
    // Снимок ядра получен, страницы заполнены.
    void ready();
    // Черновик записан ядром.
    void committed();

public slots:
    void reject() override;

protected:
    void closeEvent(QCloseEvent *event) override;

private:
    void buildUi();
    QWidget *buildIntroPage();
    QWidget *buildServicesPage();
    QWidget *buildSummaryPage();
    void loadSnapshot();
    void applySnapshot(const QJsonObject &snapshot);
    // Перенос шага «Миграция», затем снимок заново и переход на шаг target (-1 - остаться на шаге).
    void runMigration(int target);
    void rebuildNav();
    void selectNav(const QString &sid);
    void showIndex(int index);
    bool transition(int target);
    bool collectPage(const QString &sid, bool validate);
    bool collectAll(bool validate);
    void updateButtons();
    void updateSummary();
    void updateExistingSummary();
    void updateVncGuide();
    void onModeChanged(bool fresh);
    void onServicesChanged();
    bool installActive() const;

    CoreConnection *m_connection;
    CoreData *m_mainData;
    CoreData *m_draft;
    WizardContext m_ctx;
    bool m_loaded = false;
    bool m_saving = false;
    QStringList m_active;
    int m_current = 0;
    bool m_navSuppress = false;
    QSet<QString> m_pageErrors;
    QHash<QString, QPair<QJsonArray, QJsonArray>> m_modeCache;

    QLabel *m_title = nullptr;
    QLabel *m_counter = nullptr;
    QTreeWidget *m_nav = nullptr;
    QStackedWidget *m_stack = nullptr;
    QHash<QString, int> m_stackIndex;
    QHash<QString, QWidget *> m_pages;
    QPushButton *m_cancel = nullptr;
    QPushButton *m_back = nullptr;
    QPushButton *m_next = nullptr;
    QPushButton *m_finish = nullptr;

    WizardMigrationPage *m_migration = nullptr;
    WizardHostsPage *m_hosts = nullptr;
    WizardCommandsPage *m_commands = nullptr;
    WizardSshPage *m_ssh = nullptr;
    WizardTlsPage *m_tls = nullptr;
    WizardVeyonPage *m_veyon = nullptr;
    WizardVncPage *m_vnc = nullptr;
    WizardPreparePage *m_prepare = nullptr;
    WizardPackagesPage *m_packages = nullptr;
    WizardInstallPage *m_install = nullptr;
    WizardAgentPage *m_agent = nullptr;
    bool m_closing = false;  // ждём конца прерванной установки, затем закрытие

    QRadioButton *m_fresh = nullptr;
    QRadioButton *m_existing = nullptr;
    QRadioButton *m_storageUser = nullptr;
    QRadioButton *m_storageSystem = nullptr;
    QLabel *m_storageNote = nullptr;
    QJsonObject m_storageInfo;
    void moveToStorage(const QString &kind, const QString &transfer);
    QLabel *m_existingSummary = nullptr;
    QHash<QString, QCheckBox *> m_serviceChecks;
    QComboBox *m_vncServerCombo = nullptr;
    QLabel *m_vncGuide = nullptr;
    QLabel *m_summary = nullptr;
    QRadioButton *m_saveRadio = nullptr;
    QRadioButton *m_skipRadio = nullptr;
};

} // namespace dno
