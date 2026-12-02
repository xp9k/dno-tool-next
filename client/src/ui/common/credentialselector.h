#pragma once

#include <QDialog>
#include <QJsonArray>
#include <QWidget>

#include <functional>

class QComboBox;
class QPushButton;
class QTableWidget;
class QToolButton;

namespace dno {

class CoreData;

// Другой набор учётных данных (например, учётные данные камер): список, сохранение и
// тексты окна. Записи как у API: {iid, name, login, has_secret, secret_length}; при
// сохранении secret «********» - прежний.
class CredentialSource : public QObject
{
    Q_OBJECT

public:
    using QObject::QObject;
    virtual QJsonArray items() const = 0;
    virtual void save(const QJsonArray &items, QObject *context, std::function<void(bool, const QString &)> done) = 0;
    virtual QString title() const = 0;
    virtual QString hint() const = 0;
    virtual QString savedMessage() const = 0;

signals:
    void changed();
};

// Выбор учётных данных: QComboBox (имя) + кнопка окна управления учётными данными.
// С CoreData - учётные данные хостов.
class CredentialSelector : public QWidget
{
    Q_OBJECT

public:
    CredentialSelector(CoreData *data, bool allowNone, const QString &noneLabel, QWidget *parent = nullptr);
    CredentialSelector(CredentialSource *source, bool allowNone, const QString &noneLabel, QWidget *parent = nullptr);

    // Пустая строка - учётные данные не выбраны.
    QString currentIid() const;
    void setCurrentIid(const QString &iid);
    void refresh();
    // Подпись пункта без выбора (наследование), например с именем учётных данных по умолчанию.
    void setNoneLabel(const QString &label);
    QComboBox *combo() const { return m_combo; }
    QToolButton *manageButton() const { return m_manage; }

signals:
    void changed(const QString &iid);
    // Выбор пользователем в списке (не программная установка и не пересборка).
    void picked(const QString &iid);

private:
    void init();
    QJsonArray items() const;

    CoreData *m_data = nullptr;
    CredentialSource *m_source = nullptr;
    bool m_allowNone;
    QString m_noneLabel;
    QString m_desired;
    bool m_suppress = false;
    QComboBox *m_combo;
    QToolButton *m_manage;
};

// Окно «Данные для входа»: таблица Имя/Логин/Пароль, Добавить/Удалить/Сохранить/Закрыть.
// Пароли ядро не отдаёт: у записи с паролем в ячейке «********», оставить - сохранить
// прежний, очистить - удалить.
class CredentialsDialog : public QDialog
{
    Q_OBJECT

public:
    explicit CredentialsDialog(CoreData *data, QWidget *parent = nullptr);
    explicit CredentialsDialog(CredentialSource *source, QWidget *parent = nullptr);

    QTableWidget *table() const { return m_table; }
    // maskLength >= 0: пароль не передан (у записи он есть), в ячейке столько точек.
    void addRow(const QString &iid, const QString &name, const QString &login, const QString &password,
                int maskLength = -1);
    // Сохранить (открыто для тестов); результат приходит асинхронно.
    void save();

signals:
    void saved();

private:
    void init(const QString &hint);
    void load();
    QJsonArray collect() const;

    CoreData *m_data = nullptr;
    CredentialSource *m_source = nullptr;
    QTableWidget *m_table;
    QPushButton *m_add;
    QPushButton *m_delete;
    QPushButton *m_save;
    QPushButton *m_close;
};

} // namespace dno
