#pragma once

// «Настройки KDE»: личные файлы KConfig пользователя на хосте. Логику (снимок файла,
// черновик правок, проверку значений, сохранение, резервные копии, сравнение с хостом)
// держит сеанс ядра (`/hosts/{iid}/kde/sessions`); окно показывает его состояние
// (событие `kde.state` и ответы на правки) и отправляет действия по одному.

#include <QDialog>
#include <QFrame>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QLabel>
#include <QList>
#include <QSet>

#include <functional>

class QAction;
class QCheckBox;
class QComboBox;
class QDialogButtonBox;
class QDoubleSpinBox;
class QGridLayout;
class QHBoxLayout;
class QLineEdit;
class QListWidget;
class QPlainTextEdit;
class QProgressBar;
class QPushButton;
class QScrollArea;
class QSplitter;
class QStackedWidget;
class QTableWidget;
class QVBoxLayout;

namespace dno {

class CoreConnection;
struct ApiResult;
class KdeConfigDialog;

// Цвет KConfig («R,G,B» или «R,G,B,A»): строка не меняется до правки.
class KdeColorField : public QWidget
{
    Q_OBJECT

public:
    explicit KdeColorField(const QString &value, QWidget *parent = nullptr);
    QString value() const;
    QLineEdit *edit() const { return m_edit; }

signals:
    void valueChanged(const QString &value);

private:
    void choose();

    QLineEdit *m_edit;
    QPushButton *m_choose;
};

// Шрифт KConfig: семейство с хоста, остальные поля строки QFont сохраняются.
class KdeFontField : public QWidget
{
    Q_OBJECT

public:
    KdeFontField(const QString &value, const QStringList &families, int qtMajor, QWidget *parent = nullptr);
    QString value() const;
    QComboBox *family() const { return m_family; }
    QDoubleSpinBox *pointSize() const { return m_size; }
    QComboBox *weight() const { return m_weight; }
    QCheckBox *italic() const { return m_italic; }

signals:
    void valueChanged(const QString &value);

private:
    QStringList m_parts;
    QString m_raw;
    bool m_sizeChanged = false;
    bool m_weightChanged = false;
    bool m_italicChanged = false;
    QComboBox *m_family;
    QDoubleSpinBox *m_size;
    QComboBox *m_weight;
    QCheckBox *m_italic;
};

// Описание в две строки с многоточием; полный текст в подсказке.
class KdeDescriptionLabel : public QLabel
{
    Q_OBJECT

public:
    explicit KdeDescriptionLabel(const QString &text, QWidget *parent = nullptr);

protected:
    void resizeEvent(QResizeEvent *event) override;

private:
    void updateText();

    QString m_full;
};

// Карточка параметра: назначение, поле и происхождение значения.
class KdeSettingRow : public QFrame
{
    Q_OBJECT

public:
    KdeSettingRow(const QJsonObject &row, KdeConfigDialog *dialog);

    QString key() const { return m_key; }
    void sync(const QJsonObject &row);
    QWidget *editor() const { return m_editor; }
    QCheckBox *overrideBox() const { return m_override; }
    QLabel *stateLabel() const { return m_stateLabel; }
    QPushButton *revertButton() const { return m_revert; }

signals:
    void edited(const QJsonValue &value);
    void revertRequested();

protected:
    void resizeEvent(QResizeEvent *event) override;
    void paintEvent(QPaintEvent *event) override;

private:
    void buildEditor();
    void emitValue(const QJsonValue &value);
    void overrideChanged(bool checked);
    void arrange(bool compact);

    KdeConfigDialog *m_dialog;
    QJsonObject m_row;
    QString m_key;
    QJsonValue m_lastValue;
    int m_editorSeq = -1;
    bool m_editable = false;
    int m_compact = -1;
    QVBoxLayout *m_layout;
    QGridLayout *m_grid;
    QWidget *m_identity;
    QWidget *m_editorHost;
    QVBoxLayout *m_editorLayout;
    QWidget *m_statusHost;
    QLabel *m_stateLabel;
    QPushButton *m_detailsButton;
    QWidget *m_details;
    QLabel *m_sourceLabel;
    QPushButton *m_revert;
    QLabel *m_errorLabel;
    QWidget *m_editor = nullptr;
    QCheckBox *m_override = nullptr;
};

class KdeConfigDialog : public QDialog
{
    Q_OBJECT

public:
    KdeConfigDialog(CoreConnection *connection, const QString &iid, const QString &name, const QString &host,
                    QWidget *parent = nullptr);

    void handleEvent(const QString &type, const QJsonObject &data);

    // Состояние сеанса для карточек параметров.
    QJsonObject state() const { return m_state; }
    QJsonObject snapshot() const { return m_state.value(QStringLiteral("snapshot")).toObject(); }
    bool hasSnapshot() const { return m_state.value(QStringLiteral("snapshot")).isObject(); }
    bool busy() const { return m_state.value(QStringLiteral("busy")).toBool(); }
    bool ready() const { return m_state.value(QStringLiteral("ready")).toBool(); }
    bool dirty() const { return m_state.value(QStringLiteral("dirty")).toBool(); }
    int snapshotSeq() const { return m_state.value(QStringLiteral("snapshot_seq")).toInt(); }
    bool hasPendingEdit(const QString &key) const { return m_pendingSets.contains(key); }
    QString sessionId() const { return m_sessionId; }

    QListWidget *navigation() const { return m_navigation; }
    QComboBox *userCombo() const { return m_userCombo; }
    QComboBox *fileCombo() const { return m_fileCombo; }
    QLineEdit *searchEdit() const { return m_search; }
    QPushButton *saveButton() const { return m_saveButton; }
    QPushButton *reviewButton() const { return m_reviewButton; }
    QPushButton *discardButton() const { return m_discardButton; }
    QTableWidget *reviewTable() const { return m_reviewTable; }
    QListWidget *backupList() const { return m_backupList; }
    QLabel *statusLabel() const { return m_statusLabel; }
    QLabel *changeLabel() const { return m_changeLabel; }
    QString statusText() const { return m_statusText; }
    KdeSettingRow *settingRow(const QString &group, const QString &name) const;

    static QString rowKey(const QString &group, const QString &name) { return group + QChar(0x1f) + name; }

signals:
    void stateApplied();

public slots:
    void reject() override;

protected:
    void showEvent(QShowEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;
    void closeEvent(QCloseEvent *event) override;

private:
    struct PendingAction {
        QString name;
        QJsonObject body;
        std::function<void(const ApiResult &)> done;
        QString key;  // у правки - ключ параметра
    };

    void buildUi();
    QWidget *settingsPage();
    QWidget *reviewPage();
    QWidget *recoveryPage();
    void connectUi();

    void openSession();
    void sendAction(const QString &name, const QJsonObject &body = {},
                    std::function<void(const ApiResult &)> done = nullptr);
    void pump();
    void applyState(const QJsonObject &state);

    void navigate(int index, bool loadBackups = true);
    int defaultSection() const;
    void syncNavigation(const QString &filename, bool reset);
    QList<QJsonObject> filteredRows() const;
    void filter();
    void syncRows(bool force = false);
    void moreRows();
    void edit(const QString &key, const QJsonValue &value);
    void revertKey(const QString &key);
    void refresh();
    void refreshActions();
    void updateOverview();
    void updateContext();
    void setStatus(const QString &message);
    void updateReview();
    void setProfileCombo(const QString &username, int uid);
    void restoreSelectors();
    void userSelected(int index);
    void fileSelected(int index);
    void load(const QVariantMap &profile, const QString &filename);
    void reloadProfile();
    void guard(const std::function<void()> &action, const std::function<void()> &cancelled = nullptr);
    void discard();
    void saved();
    void operationError(const QString &message);
    void resolveConflict(const QJsonObject &data);
    void previewBackup();
    void showBackup(const QJsonObject &data);
    void exportRaw(bool draft);
    void showCatalog();
    void showHelp();
    void showErrorDetails();
    void focusSearch();
    void idle();
    void closeClean();

    CoreConnection *m_connection;
    QString m_iid;
    QString m_name;
    QString m_host;
    QString m_sessionId;
    QJsonObject m_state;
    qint64 m_revision = 0;
    QList<QJsonObject> m_rows;
    QHash<QString, QJsonObject> m_rowByKey;
    QList<PendingAction> m_queue;
    bool m_inFlight = false;
    QHash<QString, int> m_pendingSets;

    bool m_started = false;
    bool m_closing = false;
    bool m_closeWhenIdle = false;
    std::function<void()> m_afterSave;
    QJsonArray m_profiles;
    bool m_profilesShown = false;
    int m_appliedSeq = -1;
    bool m_hadSnapshot = false;
    QString m_shownFile;
    QString m_catalogFile = QStringLiteral("kdeglobals");
    QString m_shownCatalog;
    QString m_statusText;
    QList<int> m_visibleSections;
    QStringList m_navigationLabels;
    QStringList m_rowSignature;
    int m_rowLimit = 40;
    QHash<QString, KdeSettingRow *> m_settingRows;
    QString m_category = QStringLiteral("restrictions");

    QScrollArea *m_contentScroll;
    QPushButton *m_refreshButton;
    QPushButton *m_actionsButton;
    QAction *m_exportBaseline;
    QAction *m_exportDraft;
    QAction *m_catalogAction;
    QAction *m_helpAction;
    QLabel *m_contextLabel;
    QWidget *m_sidebar;
    QComboBox *m_userCombo;
    QPushButton *m_usersButton;
    QComboBox *m_fileCombo;
    QLabel *m_fileIdLabel;
    QSplitter *m_columns;
    QListWidget *m_navigation;
    QStackedWidget *m_pages;
    QPlainTextEdit *m_overview;
    QStackedWidget *m_profilePages;
    QWidget *m_emptyProfile;
    QLabel *m_emptyProfileLabel;
    QLabel *m_statusLabel;
    QWidget *m_operationRow;
    QProgressBar *m_progress;
    QPushButton *m_cancelButton;
    QPushButton *m_compareButton;
    QPushButton *m_detailsButton;
    QLabel *m_changeLabel;
    QDialogButtonBox *m_buttons;
    QPushButton *m_saveButton;
    QPushButton *m_closeButton;
    QPushButton *m_discardButton;
    QPushButton *m_reviewButton;
    // Страница параметров
    QLabel *m_sectionLabel;
    QLabel *m_sectionDescription;
    QLabel *m_policyNote;
    QLineEdit *m_search;
    QComboBox *m_restrictionGroup;
    QHBoxLayout *m_filtersLayout;
    QCheckBox *m_changedFilter;
    QCheckBox *m_localFilter;
    QCheckBox *m_lockedFilter;
    QScrollArea *m_rowsScroll;
    QWidget *m_rowsContent;
    QVBoxLayout *m_rowsLayout;
    QLabel *m_resultsLabel;
    QLabel *m_inheritNote;
    // Изменения и восстановление
    QLabel *m_reviewContext;
    QTableWidget *m_reviewTable;
    QPlainTextEdit *m_diffView;
    QCheckBox *m_diffToggle;
    QListWidget *m_backupList;
    QPushButton *m_loadBackupsButton;
    QPushButton *m_previewBackupButton;
};

} // namespace dno
