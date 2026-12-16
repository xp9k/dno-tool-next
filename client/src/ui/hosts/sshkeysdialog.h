#pragma once

#include <QDialog>
#include <QJsonArray>
#include <QJsonObject>

#include <QHash>

#include <optional>

class QLabel;
class QPushButton;
class QVBoxLayout;
class QTableWidget;

namespace dno {

class CoreConnection;

// Ключи пользователя (~/.ssh) копируются в хранилище ядра системных данных: служба, веб-сервер и ноды
// работают без сеанса пользователя и его файлов не читают. Ключ, с которого сняли «Доступно ядру», не
// возвращается. Ядро пользовательских данных берёт ~/.ssh само, для него ничего не делается.
void syncUserKeys(CoreConnection *connection);

// Таблица SSH-ключей (Имя, Тип, Закрытый, Открытый, По умолчанию) с кнопками Создать пару, Удалить, Экспорт,
// Импорт, Извлечь public, По умолчанию, Просмотр known_hosts: окно «Управление SSH ключами», шаг мастера
// «SSH-ключи» и страница «Ключи SSH» окна «Настройки ядра».
// Источник один, его знает ядро: файлы ~/.ssh пользователя (пользовательские данные) или хранилище ключей
// ядра (системные данные). Ядру ключи отправляются содержимым, экспорт приходит содержимым. Расширенные действия (setExtendedActions): «Вставить текст…», «Копировать
// public» и строка про источник ключей.
class SshKeysWidget : public QWidget
{
    Q_OBJECT

public:
    explicit SshKeysWidget(CoreConnection *connection, QWidget *parent = nullptr);

    QTableWidget *table() const { return m_table; }
    QJsonArray keys() const { return m_rows; }
    QString sshDir() const { return m_sshDir; }
    // Ядро берёт ключи из своего хранилища (системные данные), а не из каталога пользователя.
    bool coreStore() const { return m_coreStore; }
    void reload();
    // Сделать выбранный ключ ключом по умолчанию.
    void makeDefault();
    void setExtendedActions(bool extended);
    // Добавить ключи по содержимому: пары (имя или пусто, текст закрытого ключа).
    void addContents(const QList<QPair<QString, QString>> &items);
    void importKey(const QString &path);

signals:
    void reloaded();

private:
    std::optional<QJsonObject> selectedKey();
    void createPair();
    void deletePair();
    void exportPair();
    void pasteKey();
    void copyPublic();
    void extractPublic();
    void showKnownHosts();
    void fillTable();
    void updateSourceLabel();
    void layoutButtons();
    QString userKeyPath(const QString &name) const;
    QJsonArray scanUserKeys() const;
    QString coreNameFor(const QString &fingerprint) const;
    void buildRows();
    void resolveFingerprints();
    void setCoreAvailable(int row, bool available);
    QString importDirectory() const;

    bool m_coreStore = false;
    bool m_extended = false;
    CoreConnection *m_connection;
    QTableWidget *m_table;
    QLabel *m_source = nullptr;
    QPushButton *m_paste = nullptr;
    QPushButton *m_copyPublic = nullptr;
    QPushButton *m_extract = nullptr;
    QList<QPushButton *> m_buttons;
    QVBoxLayout *m_buttonRows = nullptr;
    // Строки таблицы: у файлов (user) и ключей ядра; в режиме хранилища ядра строка ключа пользователя помнит
    // имя копии в хранилище (core_name) - пусто, если ядру ключ недоступен.
    QJsonArray m_rows;
    QJsonArray m_coreKeys;
    QString m_coreDefault;
    QHash<QString, QString> m_privateFingerprints;
    int m_fingerprintsPending = 0;
    bool m_filling = false;
    QString m_sshDir;
};

// Окно «Управление SSH ключами»: таблица ключей (расширенный вид, как в настройках ядра) и кнопка «Закрыть».
class SshKeysDialog : public QDialog
{
    Q_OBJECT

public:
    explicit SshKeysDialog(CoreConnection *connection, QWidget *parent = nullptr);

    SshKeysWidget *keysWidget() const { return m_widget; }
    QTableWidget *table() const { return m_widget->table(); }
    void reload() { m_widget->reload(); }

signals:
    void reloaded();

private:
    SshKeysWidget *m_widget;
};

// Окно «Список known_hosts».
class KnownHostsDialog : public QDialog
{
    Q_OBJECT

public:
    explicit KnownHostsDialog(CoreConnection *connection, QWidget *parent = nullptr);
    QTableWidget *table() const { return m_table; }
    void reload();

private:
    void fill(const QJsonArray &entries);
    void save(const QJsonArray &entries);

    CoreConnection *m_connection;
    QTableWidget *m_table;
    bool m_userFile = false;  // ядро системных данных: known_hosts пользователя читает и пишет клиент
};

} // namespace dno
