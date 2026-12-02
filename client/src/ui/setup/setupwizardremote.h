#pragma once

// Удалённые шаги мастера настройки: «Подготовка» (параметры подготовки заводских
// устройств), «Пакеты» (дополнительные пакеты) и «Установка» (установка сервисов на
// отмеченные хосты ядром с ходом по событиям и отчётом как в диагностике).

#include "ui/setup/setupwizard.h"

#include <QHash>
#include <QJsonObject>
#include <QSet>
#include <QTextBrowser>

#include <functional>

class QCheckBox;
class QComboBox;
class QFormLayout;
class QLabel;
class QLineEdit;
class QListWidget;
class QListWidgetItem;
class QPlainTextEdit;
class QPushButton;
class QTabWidget;
class QTableWidget;
class QTableWidgetItem;
class QVBoxLayout;

namespace dno {

class CredentialSelector;
class CoreConnection;
class CoreData;
class DeviceTreeView;

// Учётные данные черновика для ядра {items, default_iid}: введённые пароли или «********»
// (сохранённый пароль).
QJsonObject wizardCredentialsBody(CoreData *draft, const QString &defaultIid);

// Коды итога сервиса (как у установщиков ядра).
enum InstallResultCode { ResultSuccess = 0, ResultError = 1, ResultIgnore = 2, ResultAbort = 3, ResultWaiting = 4 };

// Отчёт установки: значки и подписи кодов, строка итога хоста, HTML подробностей и текст.
namespace installreport {
QString statusIcon(int code);
QString statusText(int code);
// Одна строка вывода: причина ошибки обычно в конце, итог успеха - в начале.
QString shortLine(const QString &output, int code);
// (текст, значок) итога хоста по кодам сервисов (-1 - ожидание).
QPair<QString, QString> hostStatus(const QList<int> &codes);

struct HostEntry {
    QString name;
    QString host;
    QHash<QString, int> codes;
    QHash<QString, QString> outputs;
    QStringList info;
};
// services - [(ключ, подпись)] в порядке установки; expanded - раскрытые ключи (и "_info").
QString detailsHtml(const HostEntry &entry, const QList<QPair<QString, QString>> &services, const QSet<QString> &expanded,
                    bool showSuccesses);
QString textReport(const QList<HostEntry> &hosts, const QList<QPair<QString, QString>> &services);
} // namespace installreport

// Подробности установки: картинки «icon:<ключ>» берутся из темы иконок.
class ReportView : public QTextBrowser
{
    Q_OBJECT

public:
    using QTextBrowser::QTextBrowser;

protected:
    QVariant loadResource(int type, const QUrl &name) override;
};

class WizardPreparePage : public WizardPage
{
    Q_OBJECT

public:
    WizardPreparePage(CoreConnection *connection, CoreData *draft, QWidget *parent = nullptr);
    void onEnter(WizardContext &ctx) override;
    void collect(WizardContext &ctx) override;
    QPair<bool, QString> validate(WizardContext &ctx) override;
    QString summaryHtml(const WizardContext &ctx) const override;

    CredentialSelector *connectSelector() const { return m_connect; }
    CredentialSelector *afterSelector() const { return m_after; }
    QCheckBox *afterOtherCheck() const { return m_afterOther; }
    QCheckBox *afterDefaultCheck() const { return m_afterDefault; }
    QLabel *afterDefaultLabel() const { return m_afterDefaultLabel; }
    QTableWidget *accountsTable() const { return m_accounts; }
    QPushButton *addAccountButton() const { return m_addAccount; }
    QPushButton *removeAccountButton() const { return m_removeAccount; }
    QCheckBox *showPasswordsCheck() const { return m_showPasswords; }
    QCheckBox *keysCheck() const { return m_keyCheck; }
    QListWidget *keysList() const { return m_keys; }
    QListWidget *keyUsersList() const { return m_keyUsers; }
    QCheckBox *revokeCheck() const { return m_revoke; }
    QCheckBox *rootCheck() const { return m_rootCheck; }
    QLineEdit *rootPassword() const { return m_rootPassword; }
    QLineEdit *rootConfirm() const { return m_rootConfirm; }
    QCheckBox *permitCheck() const { return m_permitCheck; }
    QComboBox *permitCombo() const { return m_permitCombo; }
    // Добавить строку учётной записи (открыто для тестов).
    void addAccount(const QString &login = {}, const QString &password = {}, bool admin = false, bool nopasswd = false,
                    const QString &credentialIid = {});
    // Строка «Добавить»: учётная запись учётных данных «после», пока её нет в таблице.
    void onAddClicked();
    void reloadKeys();

private:
    QString afterIid() const;
    QJsonObject credentialById(const QString &iid) const;
    QString credentialLogin(const QString &iid) const;
    QString globalName() const;
    QString connectLogin() const;
    QJsonArray accountRows() const;
    QStringList checkedKeyNames() const;
    QStringList checkedKeyUsers() const;
    void rebuildKeyUsers();
    void updateAfterDefault();
    void updateRevokeLabel();
    void updateInheritLabels();
    void applyEcho(bool visible);
    QLineEdit *passwordEdit(QWidget *parent);
    void alignKeysMargin();

    CoreConnection *m_connection;
    CoreData *m_draft;
    WizardContext *m_ctx = nullptr;
    CredentialSelector *m_connect;
    CredentialSelector *m_after;
    QLabel *m_afterDefaultLabel;
    QCheckBox *m_afterOther;
    QCheckBox *m_afterDefault;
    QFormLayout *m_credentialsForm;
    bool m_afterDefaultWanted = false;
    QTableWidget *m_accounts;
    QPushButton *m_addAccount;
    QPushButton *m_removeAccount;
    QCheckBox *m_showPasswords;
    QCheckBox *m_keyCheck;
    QWidget *m_keysFields;
    QVBoxLayout *m_keysLayout;
    QListWidget *m_keys;
    QListWidget *m_keyUsers;
    QCheckBox *m_revoke;
    QCheckBox *m_rootCheck;
    QWidget *m_rootFields;
    QLineEdit *m_rootPassword;
    QLineEdit *m_rootConfirm;
    QCheckBox *m_permitCheck;
    QComboBox *m_permitCombo;
    QHash<QString, bool> m_keyUserMarks{{QStringLiteral("root"), true}};
    bool m_defaultKeyMarked = false;
    QSet<QString> m_checkedKeys;

protected:
    void showEvent(QShowEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;
};

class WizardPackagesPage : public WizardPage
{
    Q_OBJECT

public:
    explicit WizardPackagesPage(QWidget *parent = nullptr);
    // Встроенные пакеты и зависимости из снимка ядра (packages.extra, packages.dependencies).
    void setPackages(const QJsonObject &info);
    void collect(WizardContext &ctx) override;
    QPair<bool, QString> validate(WizardContext &ctx) override;
    QString summaryHtml(const WizardContext &ctx) const override;
    QStringList selectedPackages() const;
    QCheckBox *packageCheck(const QString &name) const { return m_checks.value(name); }
    QPlainTextEdit *customEdit() const { return m_custom; }

private:
    QVBoxLayout *m_listLayout;
    QHash<QString, QCheckBox *> m_checks;
    QStringList m_order;
    QHash<QString, QStringList> m_dependencies;
    QPlainTextEdit *m_custom;
};

class WizardInstallPage : public WizardPage
{
    Q_OBJECT

public:
    WizardInstallPage(CoreConnection *connection, CoreData *draft, QWidget *parent = nullptr);
    // collectAll(true) мастера: перед запуском все шаги собираются и проверяются.
    void setCollectCallback(std::function<bool()> callback) { m_collect = std::move(callback); }
    void onEnter(WizardContext &ctx) override;
    void collect(WizardContext &ctx) override;
    QString summaryHtml(const WizardContext &ctx) const override;

    bool installActive() const { return m_active; }
    bool installRan() const { return m_ran; }
    QString installId() const { return m_installId; }
    void startInstall();
    void abortInstall();
    void handleEvent(const QString &type, const QJsonObject &data);
    // Поток событий открыт заново: прежний поток закрылся, ядро свою установку прервало.
    void connectionRestored();

    DeviceTreeView *tree() const { return m_tree; }
    QTableWidget *table() const { return m_table; }
    QLabel *servicesLabel() const { return m_servicesLabel; }
    QPushButton *installButton() const { return m_install; }
    QPushButton *abortButton() const { return m_abort; }
    QPushButton *reportButton() const { return m_report; }
    ReportView *detailsView() const { return m_details; }
    QPlainTextEdit *logView() const { return m_log; }
    QTabWidget *bottomTabs() const { return m_tabs; }
    // Текст отчёта по хостам (для меню «Отчёт»).
    QString reportText(const QStringList &iids) const;
    QStringList reportIids() const { return m_rowIids; }
    QString selectedIid() const;

signals:
    void installStateChanged(bool active);

private:
    void rebuildTable();
    // Колонки сервисов дерева из таблицы состояния: все ячейки или одна.
    void syncTree();
    void syncTreeCell(const QString &iid, int column);
    QString signature() const;
    void onServiceResult(const QString &iid, const QString &service, int code, const QString &output);
    void onHostLog(const QString &host, const QString &service, const QString &message);
    void onFinished(bool aborted);
    void setActive(bool active);
    void finalizePending(int code, const QString &message);
    void updateHostItem(const QString &iid);
    void showDetails();
    void onCurrentCellChanged(int row, int column);
    void onDetailsLink(const QUrl &url);
    void showHostLog(int row);
    QList<QPair<QString, QString>> reportServices() const;
    installreport::HostEntry hostEntry(const QString &iid) const;
    void sendInstall(const QJsonObject &body);

    CoreConnection *m_connection;
    CoreData *m_draft;
    WizardContext *m_ctx = nullptr;
    std::function<bool()> m_collect;
    DeviceTreeView *m_tree;
    QLabel *m_servicesLabel;
    QTableWidget *m_table;
    bool m_syncing = false;
    bool m_rebuildQueued = false;
    QPushButton *m_report;
    QAction *m_copyHost = nullptr;
    QPushButton *m_install;
    QPushButton *m_abort;
    ReportView *m_details;
    QPlainTextEdit *m_log;
    QTabWidget *m_tabs;
    QStringList m_services;          // колонки сервисов по порядку
    QStringList m_rowIids;           // iid строк
    QHash<QString, QString> m_names; // iid -> имя
    QHash<QString, QString> m_hosts; // iid -> адрес
    QHash<QString, QHash<QString, int>> m_codes;
    QHash<QString, QHash<QString, QString>> m_outputs;
    QHash<QString, QStringList> m_info;
    QSet<QPair<QString, QString>> m_expanded;
    bool m_showSuccesses = false;
    QString m_detailsHtml;
    QString m_tableSignature;
    QString m_installId;
    QString m_afterCredential;
    bool m_preparing = false;  // план отправлен, ответ ядра ещё не пришёл
    bool m_active = false;
    bool m_ran = false;
    bool m_abortRequested = false;
};

} // namespace dno
