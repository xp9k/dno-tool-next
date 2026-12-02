#pragma once

#include "core/coreconnection.h"

#include <QDialog>
#include <QJsonObject>

class QComboBox;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QPushButton;
class QTableWidget;

namespace dno {

// «Помощь > Инструменты > Миграция»: перенос данных dno-tool (settings.json, hosts.json, commands.json) или
// базы другой копии программы в текущее хранилище. Источник не меняется.
class MigrationDialog : public QDialog
{
    Q_OBJECT

public:
    explicit MigrationDialog(CoreConnection *connection, QWidget *parent = nullptr);

    // GET /migration/defaults с домашним каталогом клиента: каталог dno-tool лежит в профиле
    // пользователя программы, а ядро (служба) не всегда знает, чей это клиент.
    static void requestDefaults(CoreConnection *connection, QObject *context, CoreConnection::Callback callback);

    void setSource(const QString &source);
    void scan();
    // Перенести отмеченное: mode - replace или merge.
    void run();

    QLineEdit *sourceEdit() const { return m_source; }
    QTableWidget *table() const { return m_table; }
    QComboBox *modeCombo() const { return m_mode; }
    QPushButton *runButton() const { return m_run; }
    QPlainTextEdit *reportView() const { return m_report; }
    QLabel *statusLabel() const { return m_status; }
    bool scanned() const { return m_scanned; }

signals:
    void migrated(const QStringList &report);

private:
    void applyScan(const QJsonObject &data);

    CoreConnection *m_connection;
    QLineEdit *m_source;
    QTableWidget *m_table;
    QComboBox *m_mode;
    QPushButton *m_run;
    QPlainTextEdit *m_report;
    QLabel *m_status;
    bool m_scanned = false;
};

} // namespace dno
