#pragma once

// «Редактор политик»: значения defaults действий в .policy на хосте. Список политик
// читает ядро по SFTP (`/hosts/{iid}/polkit/load`, события `polkit.*`), запись одного
// действия и текст команды для терминала - тоже ядро.

#include <QDialog>
#include <QHash>
#include <QJsonObject>
#include <QPointer>

class QComboBox;
class QLabel;
class QLineEdit;
class QModelIndex;
class QProgressBar;
class QPushButton;
class QSortFilterProxyModel;
class QSplitter;
class QStandardItemModel;
class QTextEdit;
class QTimer;
class QTreeView;
class QVBoxLayout;

namespace dno {

class CoreConnection;

class PolkitEditorDialog : public QDialog
{
    Q_OBJECT

public:
    PolkitEditorDialog(CoreConnection *connection, const QString &iid, const QString &name, QWidget *parent = nullptr);

    void handleEvent(const QString &type, const QJsonObject &data);
    void loadPolicies();
    void saveCurrentPolicy();
    // Выбрать действие в списке (тесты).
    bool selectAction(const QString &actionId);

    QLineEdit *searchEdit() const { return m_search; }
    QTreeView *policyView() const { return m_view; }
    QSortFilterProxyModel *policyProxy() const { return m_proxy; }
    QHash<QString, QComboBox *> comboBoxes() const { return m_combos; }
    QTextEdit *commandEdit() const { return m_command; }
    QPushButton *saveButton() const { return m_save; }
    QPushButton *refreshButton() const { return m_refresh; }
    QLabel *statusLabel() const { return m_status; }
    QJsonObject policies() const { return m_policies; }
    QString currentAction() const { return m_current; }
    bool hasDraft(const QString &actionId) const { return m_drafts.contains(actionId); }

signals:
    void loaded();
    void saved(bool ok, const QString &message);

protected:
    void done(int result) override;

private:
    void buildUi();
    void clearDetails();
    void showDetails(const QString &actionId);
    QJsonObject currentDefaults() const;
    void updateCommand();
    void syncBusy();
    bool confirmDiscard(const QString &ignored = {});
    void populateList();
    void onPolicySelected(const QModelIndex &current);
    void finishClose();

    CoreConnection *m_connection;
    QString m_iid;
    QJsonObject m_policies;
    QHash<QString, QJsonObject> m_drafts;
    QString m_current;
    QString m_loadId;
    bool m_loading = false;
    QString m_savingAction;
    bool m_closing = false;
    int m_closeResult = QDialog::Rejected;
    QList<QPair<QString, QString>> m_values;  // значение прав и подпись

    QLineEdit *m_search;
    QPushButton *m_refresh;
    QSplitter *m_splitter;
    QStandardItemModel *m_model;
    QSortFilterProxyModel *m_proxy;
    QTreeView *m_view;
    QWidget *m_detailContainer;
    QVBoxLayout *m_detailLayout;
    QLabel *m_placeholder;
    QHash<QString, QComboBox *> m_combos;
    QTextEdit *m_command;
    QPushButton *m_copy;
    QTimer *m_copyTimer;
    QProgressBar *m_progress;
    QLabel *m_status;
    QPushButton *m_save;
};

} // namespace dno
