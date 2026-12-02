#pragma once

#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QObject>

#include <optional>

namespace dno {

class CoreConnection;

// Кэш настроек и учётных данных ядра для окон: читается при подключении и по событиям
// settings.changed / credentials.changed. Секреты учётных данных ядро не отдаёт
// (has_secret, secret_length). Наборы учётных данных - по назначению (scope): hosts, cameras.
class CoreData : public QObject
{
    Q_OBJECT

public:
    explicit CoreData(CoreConnection *connection, QObject *parent = nullptr);

    CoreConnection *connection() const { return m_connection; }
    QJsonObject settings() const { return m_settings; }
    QJsonObject section(const QString &name) const { return m_settings.value(name).toObject(); }
    // Записи набора: [{iid, name, login, has_secret, secret_length}] (у черновика ещё secret).
    QJsonArray credentials(const QString &scope = HostsScope) const;
    QString defaultCredentialIid(const QString &scope = HostsScope) const;
    // Весь набор {scope, default_iid, items}.
    QJsonObject credentialSet(const QString &scope = HostsScope) const { return m_credentials.value(scope); }
    std::optional<QJsonObject> credential(const QString &iid, const QString &scope = HostsScope) const;
    // Подпись записи для списков: имя, иначе логин, иначе empty.
    static QString credentialLabel(const QJsonObject &item, const QString &empty = QString());
    int sshPort() const;
    bool loaded() const { return m_loaded; }

    void reload();
    // Черновик мастера настройки: учётные данные и настройки живут только в этом объекте
    // до «Готово», события ядра их не перечитывают, окно учётных данных сохраняет их сюда.
    void setDraft(bool draft) { m_draft = draft; }
    bool isDraft() const { return m_draft; }
    // Для тестов и окон без ядра.
    void setSettings(const QJsonObject &settings);
    // Клиентские значения профиля изменились: документ собирается заново из последнего ответа ядра.
    void applyClientSettings();
    // Набор {scope, default_iid, items}; без scope - hosts.
    void setCredentials(const QJsonObject &credentials);

    static inline const QString HostsScope = QStringLiteral("hosts");
    static inline const QString CamerasScope = QStringLiteral("cameras");

signals:
    void settingsChanged();
    void credentialsChanged();

private:
    CoreConnection *m_connection;
    QJsonObject m_settings;
    // Документ ядра без клиентских значений: по нему перенакладывается профиль после сохранения окна «Настройки».
    QJsonObject m_coreSettings;
    QHash<QString, QJsonObject> m_credentials;
    void reloadCredentials(const QString &scope);
    bool m_loaded = false;
    bool m_draft = false;
};

} // namespace dno
