#pragma once

// Функции хостов из панелей и меню (Veyon, позже «Управление»): окна параметров, запуск
// через ядро (POST /features/run) и отчёт в строке состояния по событиям feature.result.

#include <QHash>
#include <QJsonObject>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QStringList>

#include <functional>
#include <optional>

class QWidget;

namespace dno {

class CoreConnection;

// Подпись функции для строки состояния («Блокировка», «Перезапуск Veyon»...).
QString featureLabel(const QString &token);
// Набор каомодзи функции: lock, power, wake или пусто.
QString featureMood(const QString &token);
// Склонение слова «ошибка» по числу.
QString pluralErrors(int count);

// Счётчики пакета и итоговый статус (строка, состояние, подсказка).
class BatchStatus
{
public:
    BatchStatus(int total, const QString &label) : m_total(total), m_title(label) {}

    struct Message {
        QString text;
        QString state;
        QString hint;
    };
    Message record(bool ok, const QString &error = {}, const QString &detail = {});
    Message message() const;
    bool finished() const { return m_done >= m_total; }
    bool started() const { return m_done > 0; }
    void setTotal(int total) { m_total = total; }

private:
    int m_total;
    QString m_title;
    int m_done = 0;
    int m_ok = 0;
    int m_fail = 0;
    QString m_lastError;
    QString m_lastDetail;
};

// Параметры функции, спрошенные один раз на все хосты; nullopt - отменено.
// Функции без параметров возвращают пустой объект без окна.
std::optional<QJsonObject> promptFeatureArgs(QWidget *parent, const QString &token);

class FeatureRunner : public QObject
{
    Q_OBJECT

public:
    // report(текст, состояние, подсказка, каомодзи) - строка состояния главного окна.
    using Report = std::function<void(const QString &, const QString &, const QString &, const QString &)>;

    FeatureRunner(CoreConnection *connection, Report report, QObject *parent = nullptr);

    // Запустить функцию на хостах. single - точечный вызов из меню хоста: отчёт
    // «✅ <Имя>: <адрес>»; иначе сводка «N/M». address - адрес хоста для точечного отчёта.
    // shownTotal - число хостов в первой строке хода, если запущены не все (WoL без MAC).
    // notify - второй получатель тех же строк хода и итога (окно, из которого запущена функция).
    void run(const QString &token, const QStringList &iids, const QJsonObject &args, bool single,
             const QString &address = {}, int shownTotal = -1, Report notify = {});
    // Событие feature.result из потока событий.
    void handleEvent(const QJsonObject &data);
    int activeBatches() const { return int(m_batches.size()); }

private:
    struct Batch {
        QString token;
        QString label;
        QString mood;
        bool single = false;
        QString address;
        BatchStatus status{0, {}};
        Report notify;
    };

    void report(const Batch &batch, const QString &text, const QString &state, const QString &hint = {});

    CoreConnection *m_connection;
    Report m_report;
    QHash<QString, Batch> m_batches;
};

} // namespace dno
