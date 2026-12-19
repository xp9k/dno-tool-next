#pragma once

#include <QDialog>
#include <QJsonObject>
#include <QList>
#include <QPair>
#include <QWidget>

class QCheckBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QSpinBox;
class QTabWidget;

namespace dno {

class CoreConnection;
class ThumbnailConnectionWidget;

// Поля настроек VNC: общие порт и пароль. Окно «Настройки VNC» и шаг мастера
// «VNC-параметры» (там над полями строка «Выбран ...» и описание сервера, который
// ставит мастер). Какой сервер стоит на хосте, программа не хранит: его определяет сам хост.
class VncConfigWidget : public QWidget
{
    Q_OBJECT

public:
    // settings - ответ GET /vnc/settings (vnc_port, vnc_password, vnc_password_login, kmsvnc_version).
    explicit VncConfigWidget(const QJsonObject &settings, QWidget *parent = nullptr);

    // Сервер, который ставит мастер: строка над полями и описание под ними.
    void showServer(const QString &banner, const QString &server);
    int port() const;
    QString password() const;
    // Вход по паролю VNC у kmsvnc для сторонних клиентов; программа входит по TLS без пароля.
    bool passwordLogin() const;
    QCheckBox *passwordLoginBox() const { return m_passwordLogin; }

    QSpinBox *portSpin() const { return m_port; }
    QLineEdit *passwordEdit() const { return m_password; }
    QPushButton *generateButton() const { return m_generate; }
    QPushButton *showButton() const { return m_show; }
    QLabel *serverHint() const { return m_hint; }
    QLabel *serverBanner() const { return m_banner; }

    // Описание сервера: когда выбирать, плюсы и минусы (HTML).
    static QString serverDescription(const QString &server);
    // Подписи списка выбора сервера в мастере (у kmsvnc - версия пакета).
    static QList<QPair<QString, QString>> serverChoices(const QString &kmsvncVersion);

private:
    QSpinBox *m_port;
    QLineEdit *m_password;
    QPushButton *m_generate;
    QPushButton *m_show;
    QCheckBox *m_passwordLogin;
    QLabel *m_hint;
    QLabel *m_banner = nullptr;
};

// Окно «Настройки VNC». Устанавливает сервер на хосты мастер настройки, здесь только
// параметры оператора и лимиты подключений миниатюр VNC.
class VncSettingsDialog : public QDialog
{
    Q_OBJECT

public:
    VncSettingsDialog(CoreConnection *connection, const QJsonObject &settings, QWidget *parent = nullptr);
    void accept() override;

    VncConfigWidget *configWidget() const { return m_widget; }
    QSpinBox *portSpin() const { return m_widget->portSpin(); }
    QLineEdit *passwordEdit() const { return m_widget->passwordEdit(); }
    QPushButton *generateButton() const { return m_widget->generateButton(); }
    QPushButton *showButton() const { return m_widget->showButton(); }
    // Лимиты подключений миниатюр VNC (группа thumbnails.vnc), вкладка «Миниатюры».
    ThumbnailConnectionWidget *thumbnailsWidget() const { return m_thumbnails; }
    QTabWidget *tabs() const { return m_tabs; }
    void showThumbnailsTab();

private:
    void saveThumbnails();

    CoreConnection *m_connection;
    VncConfigWidget *m_widget;
    ThumbnailConnectionWidget *m_thumbnails = nullptr;
    QWidget *m_thumbnailsPage = nullptr;
    QTabWidget *m_tabs = nullptr;
    bool m_thumbnailsLoaded = false;
    bool m_saving = false;
};

} // namespace dno
