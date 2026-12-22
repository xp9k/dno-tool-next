#pragma once

#include <QDialog>
#include <QJsonArray>
#include <QJsonObject>
#include <QStringList>

class QLabel;
class QPlainTextEdit;
class QPushButton;
class QTreeWidget;
class QTreeWidgetItem;

namespace dno {

class CoreConnection;

// Журналы и копии DNO Recovery одного хоста: задания (журналы хранит сервер), журналы сеансов на разделе EFI
// хоста, предыдущая версия Recovery и копии настроек GRUB. Просмотр и удаление отмеченного; файлы хоста
// читает и удаляет ядро (по SSH из системы или по связи с Recovery).
class RecoveryLogsDialog : public QDialog
{
    Q_OBJECT

public:
    // Отмеченное: что уйдёт в запросы удаления.
    struct Selection
    {
        QStringList jobs;
        QStringList logs;
        QString previous;
        QJsonArray grub;
        qint64 size = 0;

        int count() const { return int(jobs.size() + logs.size() + grub.size()) + (previous.isEmpty() ? 0 : 1); }
        bool onHost() const { return !logs.isEmpty() || !previous.isEmpty() || !grub.isEmpty(); }
    };

    RecoveryLogsDialog(CoreConnection *connection, const QString &iid, const QString &name, QWidget *parent);

    void reload();
    // Ответы GET /partitions/jobs и GET /partitions/recovery-storage/{iid}; error - почему списка нет.
    void applyJobs(const QJsonArray &items, const QString &error = {});
    void applyStorage(const QJsonObject &storage, const QString &error = {});
    Selection selection() const;
    // Вопрос перед удалением: что удаляется и чего после этого не вернуть.
    static QString question(const QString &host, const Selection &selection);
    // «20261221-090000-operator.log» -> «21.12.2026 09:00, загружен оператором»; другое имя - как есть.
    static QString logTitle(const QString &name);

    QTreeWidget *list() const { return m_list; }
    QPlainTextEdit *text() const { return m_text; }
    QPushButton *deleteButton() const { return m_delete; }
    QLabel *status() const { return m_status; }

private:
    void fill(QTreeWidgetItem *group, const QList<QTreeWidgetItem *> &rows, const QString &empty);
    void onChanged(QTreeWidgetItem *item);
    void showItem(QTreeWidgetItem *item);
    void updateButtons();
    void removeChecked();
    void finished(const QString &error);

    CoreConnection *m_connection;
    QString m_iid;
    QString m_name;
    QTreeWidget *m_list;
    QTreeWidgetItem *m_jobs;
    QTreeWidgetItem *m_logs;
    QTreeWidgetItem *m_copies;
    QPlainTextEdit *m_text;
    QLabel *m_status;
    QPushButton *m_refresh;
    QPushButton *m_delete;
    // Почему удалить файлы хоста сейчас нельзя (ответ ядра); пусто - можно.
    QString m_cleanReason;
    QStringList m_errors;
    // Номер показа: ответ прежней строки не заменяет текст текущей.
    int m_shown = 0;
    // Запросы в пути: чтение списков и удаление.
    int m_reading = 0;
    int m_removing = 0;
};

} // namespace dno
