#pragma once

#include "core/coreconnection.h"

#include <QDialog>
#include <QJsonObject>
#include <QWidget>

#include <functional>

class QComboBox;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QPushButton;
class QTableWidget;

namespace dno {

// Перенос данных dno-tool (settings.json, hosts.json, commands.json) или базы другой копии программы
// в текущее хранилище: источник, найденное по видам, режим, отчёт. Файлы dno-tool, отмеченные в столбце
// «Удалить файл», удаляются после успешного переноса (клиентом: это файлы его пользователя); база другой
// копии не меняется. Общий для окна «Миграция» и первого шага мастера настройки.
class MigrationWidget : public QWidget
{
    Q_OBJECT

public:
    enum Column { ItemColumn, FoundColumn, RemoveColumn, ErrorColumn };

    explicit MigrationWidget(CoreConnection *connection, QWidget *parent = nullptr);

    // GET /migration/defaults с домашним каталогом клиента: каталог dno-tool лежит в профиле
    // пользователя программы, а ядро (служба) не всегда знает, чей это клиент.
    static void requestDefaults(CoreConnection *connection, QObject *context, CoreConnection::Callback callback);

    void setSource(const QString &source);
    void scan();
    // Перенести отмеченное (режим из списка), затем удалить отмеченные файлы. done(true) - выполнено,
    // done(false) - отказ, ошибка ядра или вопрос отклонён.
    void run(std::function<void(bool)> done = {});
    // Отмечать ли найденное для переноса после поиска (по умолчанию да).
    void setCheckFound(bool check) { m_checkFound = check; }
    // Отмечено, что переносить или удалять.
    bool hasSelection() const;
    bool canRun() const { return m_scanned && !m_busy && hasSelection(); }
    bool busy() const { return m_busy; }
    bool scanned() const { return m_scanned; }

    QLineEdit *sourceEdit() const { return m_source; }
    QTableWidget *table() const { return m_table; }
    QComboBox *modeCombo() const { return m_mode; }
    QPlainTextEdit *reportView() const { return m_report; }
    QLabel *statusLabel() const { return m_status; }

signals:
    // Поиск завершён, отметки или занятость изменились: кнопке запуска пора пересчитать доступность.
    void stateChanged();
    // Отметки изменил человек или новый поиск: прежний перенос больше не соответствует им.
    void selectionChanged();
    void migrated(const QStringList &report);

private:
    void applyScan(const QJsonObject &data);
    void setBusy(bool busy);
    QStringList removeFiles();
    void finish(const QStringList &report, const std::function<void(bool)> &done);

    CoreConnection *m_connection;
    QLineEdit *m_source;
    QTableWidget *m_table;
    QComboBox *m_mode;
    QPlainTextEdit *m_report;
    QLabel *m_status;
    bool m_scanned = false;
    bool m_busy = false;
    bool m_checkFound = true;
};

// «Помощь > Инструменты > Миграция».
class MigrationDialog : public QDialog
{
    Q_OBJECT

public:
    explicit MigrationDialog(CoreConnection *connection, QWidget *parent = nullptr);

    static void requestDefaults(CoreConnection *connection, QObject *context, CoreConnection::Callback callback)
    {
        MigrationWidget::requestDefaults(connection, context, std::move(callback));
    }

    void setSource(const QString &source) { m_widget->setSource(source); }
    void scan() { m_widget->scan(); }
    void run() { m_widget->run(); }

    MigrationWidget *widget() const { return m_widget; }
    QLineEdit *sourceEdit() const { return m_widget->sourceEdit(); }
    QTableWidget *table() const { return m_widget->table(); }
    QComboBox *modeCombo() const { return m_widget->modeCombo(); }
    QPushButton *runButton() const { return m_run; }
    QPlainTextEdit *reportView() const { return m_widget->reportView(); }
    QLabel *statusLabel() const { return m_widget->statusLabel(); }
    bool scanned() const { return m_widget->scanned(); }

signals:
    void migrated(const QStringList &report);

private:
    MigrationWidget *m_widget;
    QPushButton *m_run;
};

} // namespace dno
