#include "ui/settings/vncsettings.h"

#include "core/coreconnection.h"
#include "ui/common/hintlabel.h"
#include "ui/settings/thumbnailsettings.h"

#include <QCheckBox>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QRandomGenerator>
#include <QScrollArea>
#include <QSpinBox>
#include <QTabWidget>
#include <QVBoxLayout>

namespace dno {

QString VncConfigWidget::serverDescription(const QString &server)
{
    if (server == QLatin1String("kmsvnc"))
        return QStringLiteral(
            "<b>Плюсы:</b> работает в МОС 12 и 13; можно управлять компьютером до входа пользователя и после выхода из "
            "системы.<br><b>Минусы:</b> нельзя копировать текст между компьютерами; на некоторых компьютерах виден только "
            "один монитор. Нужен пароль.<br><b>Когда выбирать:</b> основной вариант, если важен постоянный доступ к "
            "компьютеру, а обмен текстом не нужен.");
    if (server == QLatin1String("krfb"))
        return QStringLiteral(
            "<b>Плюсы:</b> работает в X11 и Wayland; использует встроенный общий доступ к экрану рабочего стола KDE.<br>"
            "<b>Минусы:</b> пользователь должен сначала войти в систему. Экран входа недоступен, после выхода пользователя "
            "подключение прекращается. Нужен пароль.<br><b>Когда выбирать:</b> kmsvnc не работает, а управлять компьютером "
            "до входа пользователя не требуется.");
    return QStringLiteral(
        "<b>Плюсы:</b> можно передавать текст через панель «Буфер обмена» в браузере; можно подключаться до входа "
        "пользователя и после выхода из системы.<br><b>Минусы:</b> работает только в X11 - обычно это МОС 12. Для "
        "Wayland, который обычно используется в МОС 13, не подходит.<br><b>Когда выбирать:</b> нужна передача текста "
        "через браузер и на компьютере используется X11. Пароль необязателен.");
}

QList<QPair<QString, QString>> VncConfigWidget::serverChoices(const QString &kmsvncVersion)
{
    return {{QStringLiteral("kmsvnc"), QStringLiteral("kmsvnc %1 - основной вариант").arg(kmsvncVersion)},
            {QStringLiteral("x11vnc"), QStringLiteral("x11vnc - с обменом текстом (X11)")},
            {QStringLiteral("krfb"), QStringLiteral("KRFB - доступ после входа пользователя")}};
}

VncConfigWidget::VncConfigWidget(const QJsonObject &settings, QWidget *parent) : QWidget(parent)
{
    auto *widgetLayout = new QVBoxLayout(this);
    widgetLayout->setContentsMargins(0, 0, 0, 0);
    widgetLayout->setSpacing(8);
    m_banner = new QLabel;
    m_banner->setWordWrap(true);
    m_banner->setStyleSheet(QStringLiteral("color: gray;"));
    m_banner->setVisible(false);
    widgetLayout->addWidget(m_banner);

    auto *tab = new QWidget;
    auto *tabLayout = new QVBoxLayout(tab);
    tabLayout->setSpacing(10);
    auto *connectionGroup = new QGroupBox(QStringLiteral("Подключение"));
    auto *form = new QFormLayout(connectionGroup);
    m_port = new QSpinBox;
    m_port->setRange(1, 65535);
    m_port->setValue(5900);
    m_port->setToolTip(QStringLiteral(
        "Общий порт VNC-сервера (для всех серверов; можно переопределить per-host полем «Порт VNC» в редакторе хоста)."));
    form->addRow(QStringLiteral("Порт по умолчанию:"), m_port);
    m_password = new QLineEdit;
    m_password->setEchoMode(QLineEdit::Password);
    m_password->setPlaceholderText(QStringLiteral("Пароль (общий для всех серверов; пусто - без пароля, только x11vnc)"));
    form->addRow(QStringLiteral("Пароль:"), m_password);
    auto *generateRow = new QHBoxLayout;
    m_generate = new QPushButton(QStringLiteral("Сгенерировать"));
    connect(m_generate, &QPushButton::clicked, this, [this] {
        // 12 случайных букв и цифр.
        static const QString alphabet = QStringLiteral("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789");
        QString password;
        for (int i = 0; i < 12; ++i)
            password.append(alphabet.at(QRandomGenerator::system()->bounded(int(alphabet.size()))));
        m_password->setText(password);
    });
    generateRow->addWidget(m_generate);
    m_show = new QPushButton(QStringLiteral("Показать"));
    m_show->setCheckable(true);
    connect(m_show, &QPushButton::toggled, this,
            [this](bool checked) { m_password->setEchoMode(checked ? QLineEdit::Normal : QLineEdit::Password); });
    generateRow->addWidget(m_show);
    generateRow->addStretch();
    form->addRow(QString(), generateRow);
    m_passwordLogin = new QCheckBox(QStringLiteral("Вход по паролю для других программ VNC"));
    m_passwordLogin->setChecked(true);
    form->addRow(QString(), m_passwordLogin);
    auto *loginHint = new HintLabel(QStringLiteral(
        "Программа входит в kmsvnc без пароля, по TLS с ключом своего ядра: так же она открывает консоль DNO Recovery "
        "и экран установщика ISO на этом порту. Без флажка kmsvnc принимает только программу; флажок применяется "
        "при установке kmsvnc Мастером настройки."));
    loginHint->setWordWrap(true);
    form->addRow(QString(), loginHint);
    tabLayout->addWidget(connectionGroup);
    m_hint = new QLabel;
    m_hint->setWordWrap(true);
    m_hint->setTextFormat(Qt::RichText);
    m_hint->setVisible(false);
    tabLayout->addWidget(m_hint);
    tabLayout->addStretch();
    widgetLayout->addWidget(tab);
    auto *wizardHint = new QLabel(QStringLiteral(
        "Установка и обновление VNC-сервера на хостах выполняется Мастером настройки (Помощь > Инструменты > Мастер настройки)."));
    wizardHint->setWordWrap(true);
    wizardHint->setStyleSheet(QStringLiteral("color: gray;"));
    widgetLayout->addWidget(wizardHint);

    m_port->setValue(settings.value(QStringLiteral("vnc_port")).toInt(5900));
    m_password->setText(settings.value(QStringLiteral("vnc_password")).toString());
    m_passwordLogin->setChecked(settings.value(QStringLiteral("vnc_password_login")).toBool(true));
}

bool VncConfigWidget::passwordLogin() const
{
    return m_passwordLogin->isChecked();
}

void VncConfigWidget::showServer(const QString &banner, const QString &server)
{
    m_banner->setText(banner);
    m_banner->setVisible(true);
    m_hint->setText(serverDescription(server));
    m_hint->setVisible(true);
}

int VncConfigWidget::port() const
{
    return m_port->value();
}

QString VncConfigWidget::password() const
{
    return m_password->text();
}

VncSettingsDialog::VncSettingsDialog(CoreConnection *connection, const QJsonObject &settings, QWidget *parent)
    : QDialog(parent), m_connection(connection)
{
    setSizeGripEnabled(true);
    setWindowTitle(QStringLiteral("Настройки VNC"));
    setMinimumWidth(560);
    setMinimumHeight(480);
    resize(640, 600);
    auto *layout = new QVBoxLayout(this);
    m_tabs = new QTabWidget;
    m_widget = new VncConfigWidget(settings);
    m_tabs->addTab(m_widget, QStringLiteral("Подключение"));
    // Лимиты подключений миниатюр VNC: значения приходят от ядра, до ответа вкладка неактивна.
    auto *scroll = new QScrollArea;
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    m_thumbnails = new ThumbnailConnectionWidget(QStringLiteral("vnc"));
    auto *page = new QWidget;
    auto *pageLayout = new QVBoxLayout(page);
    pageLayout->addWidget(m_thumbnails);
    pageLayout->addStretch();
    scroll->setWidget(page);
    m_thumbnailsPage = scroll;
    m_thumbnailsPage->setEnabled(false);
    m_tabs->addTab(m_thumbnailsPage, QStringLiteral("Миниатюры"));
    layout->addWidget(m_tabs, 1);
    if (m_connection) {
        m_connection->get(QStringLiteral("/thumbnails/settings"), this, [this](const ApiResult &result) {
            if (!result.ok)
                return;
            const QJsonObject state = result.object();
            const QJsonObject thumbnails = state.value(QStringLiteral("settings")).toObject();
            m_thumbnails->setValues(thumbnails.value(QStringLiteral("vnc")).toObject(),
                                    thumbnails.value(QStringLiteral("resources")).toObject()
                                        .value(QStringLiteral("max_session_records")).toInt(256));
            m_thumbnails->setHostCount(state.value(QStringLiteral("hosts")).toObject().value(QStringLiteral("vnc")).toInt());
            m_thumbnails->setMachineLocked(!m_connection->canManageMachine());
            m_thumbnailsPage->setEnabled(true);
            m_thumbnailsLoaded = true;
        });
    }

    auto *buttons = new QDialogButtonBox;
    buttons->addButton(QStringLiteral("Сохранить"), QDialogButtonBox::AcceptRole);
    buttons->addButton(QStringLiteral("Отмена"), QDialogButtonBox::RejectRole);
    connect(buttons, &QDialogButtonBox::accepted, this, &VncSettingsDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &VncSettingsDialog::reject);
    layout->addWidget(buttons);
}

void VncSettingsDialog::accept()
{
    if (m_saving)
        return;
    m_saving = true;
    const QJsonObject body{{QStringLiteral("vnc_port"), m_widget->port()},
                           {QStringLiteral("vnc_password"), m_widget->password()},
                           {QStringLiteral("vnc_password_login"), m_widget->passwordLogin()}};
    m_connection->request(QByteArrayLiteral("PUT"), QStringLiteral("/vnc/settings"), body, {}, this, [this](const ApiResult &result) {
        if (result.ok) {
            saveThumbnails();
            return;
        }
        m_saving = false;
        QMessageBox::critical(this, QStringLiteral("Сохранение VNC"), QStringLiteral("Не удалось сохранить настройки VNC."));
    });
}

void VncSettingsDialog::saveThumbnails()
{
    // Лимиты миниатюр - параметры машины: без прав они только для просмотра и не отправляются.
    if (!m_thumbnailsLoaded || !m_connection->canManageMachine()) {
        m_saving = false;
        QDialog::accept();
        return;
    }
    const QJsonObject body{{QStringLiteral("changes"), QJsonObject{{QStringLiteral("vnc"), m_thumbnails->values()}}}};
    m_connection->request(QByteArrayLiteral("PUT"), QStringLiteral("/thumbnails/settings"), body, {}, this,
                          [this](const ApiResult &result) {
                              m_saving = false;
                              if (result.ok) {
                                  QDialog::accept();
                                  return;
                              }
                              m_tabs->setCurrentWidget(m_thumbnailsPage);
                              QMessageBox::warning(this, QStringLiteral("Миниатюры VNC"),
                                                   QStringLiteral("Не удалось сохранить лимиты миниатюр: %1").arg(result.message));
                          });
}

void VncSettingsDialog::showThumbnailsTab()
{
    m_tabs->setCurrentWidget(m_thumbnailsPage);
}

} // namespace dno
