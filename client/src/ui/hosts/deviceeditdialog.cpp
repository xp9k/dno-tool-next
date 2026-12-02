#include "ui/hosts/deviceeditdialog.h"

#include "protocol/hostvalidation.h"
#include "ui/common/credentialselector.h"
#include "ui/common/coredata.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QSpinBox>
#include <QTabWidget>
#include <QVBoxLayout>

namespace dno {

namespace {

const QString LocaleDefault = QStringLiteral("По умолчанию (наследовать)");
const QString LocaleDisabled = QStringLiteral("(отключить)");

QFormLayout *makeTab(QTabWidget *tabs, const QString &title, QWidget **page = nullptr)
{
    // Вкладка с формой; строки прижаты кверху, свободное место снизу.
    auto *widget = new QWidget;
    auto *outer = new QVBoxLayout(widget);
    auto *form = new QFormLayout;
    form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    outer->addLayout(form);
    outer->addStretch(1);
    tabs->addTab(widget, title);
    if (page)
        *page = widget;
    return form;
}

} // namespace

QStringList DeviceEditDialog::standardLocales()
{
    // Стандартные локали списка.
    return {QStringLiteral("ru_RU.UTF-8"), QStringLiteral("en_US.UTF-8"), QStringLiteral("C.UTF-8"),
            QStringLiteral("C"),           QStringLiteral("POSIX"),       QStringLiteral("ru_UA.UTF-8"),
            QStringLiteral("uk_UA.UTF-8"), QStringLiteral("be_BY.UTF-8"), QStringLiteral("kk_KZ.UTF-8"),
            QStringLiteral("ky_KG.UTF-8"), QStringLiteral("uz_UZ.UTF-8"), QStringLiteral("tg_TJ.UTF-8"),
            QStringLiteral("mn_MN.UTF-8"), QStringLiteral("hy_AM.UTF-8"), QStringLiteral("ka_GE.UTF-8"),
            QStringLiteral("az_AZ.UTF-8"), QStringLiteral("bg_BG.UTF-8"), QStringLiteral("sr_RS.UTF-8"),
            QStringLiteral("de_DE.UTF-8"), QStringLiteral("fr_FR.UTF-8"), QStringLiteral("es_ES.UTF-8"),
            QStringLiteral("pt_BR.UTF-8"), QStringLiteral("it_IT.UTF-8"), QStringLiteral("pl_PL.UTF-8"),
            QStringLiteral("cs_CZ.UTF-8"), QStringLiteral("nl_NL.UTF-8"), QStringLiteral("da_DK.UTF-8"),
            QStringLiteral("nb_NO.UTF-8"), QStringLiteral("sv_SE.UTF-8"), QStringLiteral("fi_FI.UTF-8"),
            QStringLiteral("et_EE.UTF-8"), QStringLiteral("lv_LV.UTF-8"), QStringLiteral("lt_LT.UTF-8")};
}

DeviceEditDialog::DeviceEditDialog(CoreData *data, const QJsonObject &host, QWidget *parent)
    : QDialog(parent), m_original(host), m_data(data)
{
    setSizeGripEnabled(true);
    setWindowTitle(QStringLiteral("Редактирование устройства"));
    auto *layout = new QVBoxLayout(this);
    setMinimumWidth(380);
    m_tabs = new QTabWidget;
    layout->addWidget(m_tabs, 1);

    // «Основное»: имя хоста, адрес и MAC для Wake-on-LAN.
    QFormLayout *form = makeTab(m_tabs, QStringLiteral("Основное"));
    m_name = new QLineEdit(host.value(QStringLiteral("name")).toString());
    form->addRow(new QLabel(QStringLiteral("Имя:")), m_name);
    m_host = new QLineEdit(host.value(QStringLiteral("host")).toString());
    m_host->setPlaceholderText(QStringLiteral("IP-адрес или имя хоста"));
    form->addRow(new QLabel(QStringLiteral("Адрес хоста:")), m_host);
    m_mac = new QLineEdit(host.value(QStringLiteral("mac_address")).toString());
    m_mac->setPlaceholderText(QStringLiteral("00:11:22:33:44:55"));
    m_mac->setToolTip(QStringLiteral("MAC-адрес для включения хоста через Wake-on-LAN."));
    form->addRow(new QLabel(QStringLiteral("MAC-адрес:")), m_mac);

    // «SSH»: данные для входа, порт, локаль команд и исключение sudo.
    QFormLayout *ssh = makeTab(m_tabs, QStringLiteral("SSH"), &m_sshTab);
    auto *userLabel = new QLabel(QStringLiteral("Данные для входа:"));
    userLabel->setToolTip(QStringLiteral("Учётные данные для входа на хост."));
    m_credential = new CredentialSelector(data, true, QStringLiteral("(наследовать глобальные)"));
    m_credential->setCurrentIid(host.value(QStringLiteral("credential_iid")).toString());
    ssh->addRow(userLabel, m_credential);
    m_port = new QSpinBox;
    m_port->setRange(1, 65535);
    const int port = host.value(QStringLiteral("port")).toInt();
    m_port->setValue(port > 0 ? port : data->sshPort());
    ssh->addRow(new QLabel(QStringLiteral("Порт SSH:")), m_port);

    // Локаль: «По умолчанию» - наследовать (поля нет), «(отключить)» - пустая строка.
    m_locale = new QComboBox;
    m_locale->setEditable(true);
    m_locale->addItem(LocaleDefault);
    m_locale->addItem(LocaleDisabled);
    m_locale->addItems(standardLocales());
    const QJsonValue locale = host.value(QStringLiteral("locale"));
    if (locale.isUndefined() || locale.isNull()) {
        m_locale->setCurrentIndex(0);
    } else if (locale.toString().isEmpty()) {
        m_locale->setCurrentIndex(1);
    } else {
        int index = m_locale->findText(locale.toString());
        if (index < 0) {
            m_locale->insertItem(2, locale.toString());
            index = 2;
        }
        m_locale->setCurrentIndex(index);
    }
    m_locale->setPlaceholderText(QStringLiteral("ru_RU.UTF-8"));
    m_locale->setToolTip(QStringLiteral(
        "Локаль, экспортируемая перед выполнением SSH-команд на этом хосте\n"
        "(LANG/LC_ALL/LC_CTYPE).\n\n"
        "«По умолчанию» - наследует глобальную настройку SSH.\n"
        "«(отключить)» - не экспортировать локаль (если на хосте\n"
        "ru_RU.UTF-8 не сгенерирована, устраняет предупреждение setlocale).\n\n"
        "Можно выбрать из списка или ввести свою."));
    ssh->addRow(new QLabel(QStringLiteral("Локаль:")), m_locale);
    m_noSudo = new QCheckBox(QStringLiteral("Не повышать права через sudo"));
    const QJsonValue useSudo = host.value(QStringLiteral("use_sudo"));
    m_noSudo->setChecked(useSudo.isBool() && !useSudo.toBool());
    m_noSudo->setToolTip(QStringLiteral(
        "При входе не под root команды выполняются через sudo, пароль берётся\n"
        "из учётных данных. Отметьте, если у учётной записи нет прав sudo или команды\n"
        "должны работать от самого пользователя входа (его HOME, его файлы).\n"
        "Вход под root галочка не меняет."));
    ssh->addRow(m_noSudo);

    // «Экран»: VNC-порт и источник миниатюр.
    QFormLayout *remote = makeTab(m_tabs, QStringLiteral("Экран"));
    m_vncPort = new QSpinBox;
    m_vncPort->setRange(0, 65535);
    m_vncPort->setSpecialValueText(QStringLiteral("Глобальный"));
    m_vncPort->setValue(host.value(QStringLiteral("vnc_port")).toInt());
    m_vncPort->setToolTip(QStringLiteral("Порт VNC-сервера на этом хосте (kmsvnc, x11vnc и KRFB).\n"
                                         "«Глобальный» (0) - использовать порт из настроек VNC."));
    remote->addRow(new QLabel(QStringLiteral("Порт VNC:")), m_vncPort);
    m_thumbnail = new QComboBox;
    m_thumbnail->addItem(QStringLiteral("По умолчанию"), QString());
    m_thumbnail->addItem(QStringLiteral("Veyon"), QStringLiteral("veyon"));
    m_thumbnail->addItem(QStringLiteral("VNC"), QStringLiteral("vnc"));
    m_thumbnail->setCurrentIndex(qMax(0, m_thumbnail->findData(host.value(QStringLiteral("thumbnail_backend")).toString())));
    m_thumbnail->setToolTip(QStringLiteral("По умолчанию - общая настройка миниатюр этого экземпляра."));
    remote->addRow(QStringLiteral("Источник миниатюр:"), m_thumbnail);

    m_error = new QLabel;
    m_error->setWordWrap(true);
    m_error->setStyleSheet(QStringLiteral("color: #d1242f;"));
    m_error->hide();
    layout->addWidget(m_error);

    m_buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    connect(m_buttons, &QDialogButtonBox::accepted, this, &DeviceEditDialog::submit);
    connect(m_buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    layout->addWidget(m_buttons);
    m_name->setFocus();
    resize(420, 260);
}

QJsonObject DeviceEditDialog::values() const
{
    // Формат hosts.json: необязательные поля только при значении.
    QJsonObject device{{QStringLiteral("name"), m_name->text()}, {QStringLiteral("host"), m_host->text()}};
    if (m_port->value() != m_data->sshPort())
        device.insert(QStringLiteral("port"), m_port->value());
    if (!m_credential->currentIid().isEmpty())
        device.insert(QStringLiteral("credential_iid"), m_credential->currentIid());
    if (!m_mac->text().isEmpty())
        device.insert(QStringLiteral("mac_address"), m_mac->text());
    if (m_vncPort->value() > 0)
        device.insert(QStringLiteral("vnc_port"), m_vncPort->value());
    if (!m_thumbnail->currentData().toString().isEmpty())
        device.insert(QStringLiteral("thumbnail_backend"), m_thumbnail->currentData().toString());
    if (m_noSudo->isChecked())
        device.insert(QStringLiteral("use_sudo"), false);
    const QString locale = m_locale->currentText().trimmed();
    if (locale != LocaleDefault)
        device.insert(QStringLiteral("locale"), locale == LocaleDisabled ? QString() : locale);
    return device;
}

QJsonObject DeviceEditDialog::changes() const
{
    const QJsonObject now = values();
    QJsonObject patch;
    for (const QString &key :
         {QStringLiteral("name"), QStringLiteral("host"), QStringLiteral("port"), QStringLiteral("credential_iid"),
          QStringLiteral("mac_address"), QStringLiteral("vnc_port"), QStringLiteral("thumbnail_backend"),
          QStringLiteral("use_sudo"), QStringLiteral("locale")}) {
        const QJsonValue before = m_original.value(key);
        const QJsonValue after = now.value(key);
        const bool beforeSet = !before.isUndefined() && !before.isNull();
        const bool afterSet = !after.isUndefined();
        if (beforeSet == afterSet && (!afterSet || before == after))
            continue;
        patch.insert(key, afterSet ? after : QJsonValue(QJsonValue::Null));
    }
    return patch;
}

void DeviceEditDialog::showError(const QString &message)
{
    setBusy(false);
    m_error->setText(message);
    m_error->show();
}

void DeviceEditDialog::setBusy(bool busy)
{
    m_buttons->button(QDialogButtonBox::Ok)->setEnabled(!busy);
}

void DeviceEditDialog::submit()
{
    if (!m_buttons->button(QDialogButtonBox::Ok)->isEnabled())
        return;
    const QJsonObject device = values();
    const QString error = protocol::validateHost(device);
    if (!error.isEmpty()) {
        showError(error);
        return;
    }
    // Вход не под root идёт через sudo, пароль берётся из учётных данных (своих, иначе по умолчанию).
    QString credentialIid = m_credential->currentIid();
    if (credentialIid.isEmpty())
        credentialIid = m_data->defaultCredentialIid();
    const std::optional<QJsonObject> credential = m_data->credential(credentialIid);
    QString login = credential ? credential->value(QStringLiteral("login")).toString().trimmed() : QString();
    if (login.isEmpty())
        login = QStringLiteral("root");
    const bool hasPassword = credential && credential->value(QStringLiteral("has_secret")).toBool();
    if (login != QLatin1String("root") && !m_noSudo->isChecked() && !hasPassword) {
        bool keep = false;
        if (m_sudoAnswer >= 0) {
            keep = m_sudoAnswer == 1;
        } else {
            QMessageBox box(QMessageBox::Warning, QStringLiteral("Пароль для sudo"),
                            QStringLiteral("Хост входит под «%1», команды выполняются через sudo, "
                                           "но в учётных данных нет пароля.\n\n"
                                           "Без пароля sudo работает, только если на хосте он настроен "
                                           "без пароля (NOPASSWD). Иначе выберите учётные данные с паролем или "
                                           "отметьте «Не повышать права через sudo».")
                                .arg(login),
                            QMessageBox::NoButton, this);
            QPushButton *back = box.addButton(QStringLiteral("Указать учётные данные"), QMessageBox::RejectRole);
            QPushButton *keepButton = box.addButton(QStringLiteral("Сохранить как есть"), QMessageBox::AcceptRole);
            box.setDefaultButton(back);
            box.setEscapeButton(back);
            box.exec();
            keep = box.clickedButton() == keepButton;
        }
        if (!keep) {
            m_tabs->setCurrentWidget(m_sshTab);
            m_credential->setFocus();
            return;
        }
    }
    m_error->hide();
    setBusy(true);
    emit submitted();
}

} // namespace dno
