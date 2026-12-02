#pragma once

#include <QHash>
#include <QJsonObject>
#include <QJsonValue>
#include <QObject>
#include <QString>
#include <QStringList>

namespace dno {

class CoreConnection;
struct ApiResult;

// Данные инструмента в базе ядра (/storage/tools/<имя>, /storage/host-data/<имя>): кэш
// пар ключ-значение и данных по хостам, перечитывается по storage.changed своего
// пространства, storage.reloaded и resync. Данные хоста ядро удаляет вместе с хостом,
// кэш убирает их по hosts.changed.
//
// Секрет в значении: запись {"$secret": "<текст>"} - сохранить защищённым,
// {"$secret": true} - оставить прежний; при чтении ядро отдаёт {"$secret": true|false}.
class ToolData : public QObject
{
    Q_OBJECT

public:
    ToolData(CoreConnection *connection, QString name, QObject *parent = nullptr);

    QString name() const { return m_name; }
    bool isLoaded() const { return m_loaded; }

    // Пары ключ-значение.
    QJsonObject values() const { return m_values; }
    QJsonValue value(const QString &key, const QJsonValue &fallback = QJsonValue()) const;
    void reload();
    void setValue(const QString &key, const QJsonValue &value);
    void remove(const QString &key);
    void patch(const QJsonObject &set, const QStringList &remove);

    // Данные по хостам (кэш заполняется reloadHosts).
    QJsonObject hostValues(const QString &iid) const { return m_hosts.value(iid); }
    QJsonValue hostValue(const QString &iid, const QString &key, const QJsonValue &fallback = QJsonValue()) const;
    // iid -> значение ключа у хостов, где он есть.
    QHash<QString, QJsonValue> valuesByKey(const QString &key) const;
    QStringList hosts() const { return m_hosts.keys(); }
    void reloadHosts();
    void setHostValue(const QString &iid, const QString &key, const QJsonValue &value);
    void patchHost(const QString &iid, const QJsonObject &set, const QStringList &remove);
    void clearHost(const QString &iid);

    // Удалить все данные инструмента в ядре: пары, данные по хостам и его таблицы
    // (DELETE /storage/tools/<имя>). Другие экземпляры перечитываются по событию.
    void clearAll();

    // Значение-секрет для записи: {"$secret": plain}.
    static QJsonObject secretValue(const QString &plain);
    // Значение - сохранённый секрет (непустой).
    static bool hasSecret(const QJsonValue &value);

signals:
    void loaded();
    void changed(const QStringList &keys);
    void hostDataChanged(const QStringList &iids, const QStringList &keys);
    void failed(const QString &message);

private:
    void onEvent(const QJsonObject &event);
    void reloadHost(const QString &iid);
    bool check(const ApiResult &result);
    QString toolPath() const;
    QString hostPath(const QString &iid) const;

    CoreConnection *m_connection;
    QString m_name;
    QJsonObject m_values;
    QHash<QString, QJsonObject> m_hosts;
    bool m_loaded = false;
};

} // namespace dno
