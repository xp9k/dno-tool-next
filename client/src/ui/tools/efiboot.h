#pragma once

// «Загрузка EFI» редактора разделов: записи загрузки UEFI одного хоста (Boot####, BootOrder) по SSH.
// Список - порядок загрузки (строки сверху вниз), отметка строки - запись включена. Записи создаются
// и изменяются по разделу EFI и файлу на нём (выбор файла - обзор файлов раздела), перемещаются,
// включаются и отключаются, удаляются; «Следующая загрузка» - загрузка один раз. «Восстановить
// записи» дополняет список по загрузчикам на разделах EFI (POST /partitions/efi/rebuild). Изменения
// копятся в окне и выполняются на хосте только по «Применить»: ядро проверяет их
// (POST /partitions/efi/plan), окно спрашивает подтверждение, запуск efi_apply (/partitions/runs,
// события partitions.*) меняет NVRAM и читает записи заново. С деревом хостов (вариант «Загрузка EFI»
// окна «Диски и резервные копии») хост выбирается радиокнопкой слева, без него (кнопка редактора
// разделов) окно открыто для одного хоста.

#include <QDialog>
#include <QJsonArray>
#include <QJsonObject>
#include <QHash>

class QAction;
class QLabel;
class QSpinBox;
class QToolBar;
class QTreeWidget;
class QTreeWidgetItem;
class QProgressBar;
class QLineEdit;
class QTimer;

namespace dno {

class CoreConnection;
class DeviceTreeView;
class HintLabel;

class EfiBootDialog : public QDialog
{
    Q_OBJECT

public:
    enum Column { NameColumn = 0, NumberColumn, FileColumn, PartitionColumn, StateColumn, ColumnCount };
    enum Action { CreateAction = 0, EditAction, DeleteAction, UpAction, DownAction, NextAction, OrderAction,
                  RebuildAction, ResetAction, ApplyAction, RefreshAction, ActionCount };
    static constexpr int KeyRole = Qt::UserRole + 81;

    EfiBootDialog(CoreConnection *connection, const QString &iid, const QString &hostName, QWidget *parent = nullptr);
    // С деревом хостов слева: записи читаются после выбора хоста.
    EfiBootDialog(CoreConnection *connection, const QJsonArray &tree, QWidget *parent = nullptr);

    // Окно внутри другого окна («Диски и резервные копии»): дочерний виджет, кнопки «Закрыть» нет.
    void setEmbedded();
    DeviceTreeView *hostTree() const { return m_hosts; }

    void handleEvent(const QString &type, const QJsonObject &data);

    QString hostIid() const { return m_iid; }
    QTreeWidget *table() const { return m_table; }
    QAction *action(Action id) const { return m_actions.value(id); }
    QToolBar *toolbar() const { return m_toolbar; }
    QAction *optionsButton() const { return m_optionsButton; }
    QLabel *status() const { return m_status; }
    QSpinBox *timeoutBox() const { return m_timeout; }
    HintLabel *hint() const { return m_hint; }
    bool isRunning() const { return !m_runId.isEmpty(); }
    QString runAction() const { return m_runAction; }

    // Записи хоста (ответ efi_inspect): изменения окна сбрасываются.
    void applyEfi(const QJsonObject &efi, const QString &fingerprint);
    QJsonObject efi() const { return m_efi; }
    // Желаемое состояние для ядра: {entries: [{key, num, label, device, file, args, active, in_order}], next,
    // timeout}; записи в порядке строк.
    QJsonObject desired() const;
    bool isDirty() const;
    // Список записей окна целиком (ответ «Восстановить записи»).
    void setEntries(const QJsonArray &entries);
    QJsonArray entries() const { return m_entries; }

    // Действия со строкой (тесты вызывают их без окон ввода).
    QString currentKey() const;
    void selectKey(const QString &key);
    void addEntry(QJsonObject entry);
    void updateEntry(const QString &key, const QJsonObject &changes);
    void deleteSelected();
    void moveSelected(int delta);
    void toggleNext();
    void toggleOrder();
    void resetChanges();

    bool startInspect();
    // Запуск efi_apply без вопроса (его задаёт «Применить» после проверки ядром).
    bool startApply();

signals:
    void runningChanged(bool running);

public slots:
    void reject() override;

protected:
    void closeEvent(QCloseEvent *event) override;

private:
    void build(const QJsonArray *tree);
    void hostChanged();
    QAction *makeAction(Action id, const QString &text, const char *icon, const QString &tip);
    void rebuildTable();
    void updateActions();
    void setRunning(const QString &runId, const QString &action);
    void onFinished(const QJsonObject &data);
    bool confirmClose();
    int indexOf(const QString &key) const;
    QJsonObject original(const QString &num) const;
    QString nextKey();

    void createEntry();
    void editEntry();
    void rebuildEntries();
    void applyChanges();

    CoreConnection *m_connection;
    QString m_iid;
    QString m_hostName;
    QLabel *m_title = nullptr;
    QLabel *m_current = nullptr;
    HintLabel *m_hint = nullptr;
    QToolBar *m_toolbar = nullptr;
    QTreeWidget *m_table = nullptr;
    QSpinBox *m_timeout = nullptr;
    QProgressBar *m_progress = nullptr;
    QLabel *m_status = nullptr;
    QHash<int, QAction *> m_actions;
    DeviceTreeView *m_hosts = nullptr;
    QLineEdit *m_search = nullptr;
    QTimer *m_hostTimer = nullptr;
    QWidget *m_closeButton = nullptr;
    QAction *m_optionsButton = nullptr;
    QHash<QString, QString> m_names;

    QJsonObject m_efi;
    QString m_fingerprint;
    QJsonArray m_entries;
    QString m_next;
    QJsonObject m_initial;
    QJsonObject m_pendingEfi;
    QString m_pendingFingerprint;
    QString m_runId;
    QString m_runAction;
    int m_newId = 1;
    bool m_syncing = false;
};

} // namespace dno
