#include "ui/hosts/iprangedialog.h"

#include "ui/common/credentialselector.h"
#include "ui/common/coredata.h"
#include "ui/hosts/hostparsing.h"

#include <QDialogButtonBox>
#include <QFormLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QSpinBox>

namespace dno {

namespace {
constexpr int MaxAddresses = 1024;
}

IpRangeDialog::IpRangeDialog(CoreData *data, QWidget *parent) : QDialog(parent), m_data(data)
{
    setSizeGripEnabled(true);
    setWindowTitle(QStringLiteral("Добавить диапазон IP"));
    setMinimumWidth(400);
    auto *form = new QFormLayout(this);

    m_range = new QLineEdit;
    m_range->setPlaceholderText(QStringLiteral("192.168.1.0/24 · 192.168.1.1-15 · 192.168.1.1-192.168.1.254"));
    m_range->setToolTip(QStringLiteral("Подсеть: 192.168.1.0/24\nКороткий диапазон: 192.168.1.1-15\n"
                                       "Полный диапазон: 192.168.1.1-192.168.1.254"));
    form->addRow(QStringLiteral("Диапазон:"), m_range);

    m_prefix = new QLineEdit(QStringLiteral("host"));
    m_prefix->setPlaceholderText(QStringLiteral("host"));
    m_prefix->setToolTip(QStringLiteral("Префикс для имени каждого устройства.\n"
                                        "Имена будут вида: префикс-1, префикс-2, ..."));
    form->addRow(QStringLiteral("Префикс имени:"), m_prefix);

    m_port = new QSpinBox;
    m_port->setRange(1, 65535);
    m_port->setValue(data->sshPort());
    m_port->setToolTip(QStringLiteral("SSH-порт по умолчанию для всех устройств (текущий: %1)").arg(data->sshPort()));
    form->addRow(QStringLiteral("Порт:"), m_port);

    m_credential = new CredentialSelector(data, true, QStringLiteral("(наследовать глобальные)"));
    m_credential->setToolTip(QStringLiteral("Учётные данные (логин/пароль) для SSH-подключения\n"
                                            "ко всем устройствам в диапазоне.\n\n"
                                            "(наследовать глобальные) - использовать учётные данные\n"
                                            "по умолчанию из настроек.\n\n"
                                            "Кнопка справа открывает окно управления учётными данными."));
    form->addRow(QStringLiteral("Учётные данные:"), m_credential);

    m_count = new QLabel;
    form->addRow(m_count);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    connect(buttons, &QDialogButtonBox::accepted, this, [this] {
        if (!devices(true).isEmpty())
            accept();
    });
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    form->addRow(buttons);
    connect(m_range, &QLineEdit::textChanged, this, &IpRangeDialog::updateCount);
}

void IpRangeDialog::updateCount()
{
    const std::optional<int> count = countIpRange(m_range->text());
    m_count->setText(count ? QStringLiteral("Будет добавлено устройств: %1").arg(*count) : QString());
}

QList<QJsonObject> IpRangeDialog::devices(bool showErrors)
{
    ParseError error;
    const std::optional<QStringList> ips = parseIpRange(m_range->text(), MaxAddresses, &error);
    if (!ips) {
        if (showErrors)
            QMessageBox::warning(this, error.title, error.text);
        return {};
    }
    if (ips->isEmpty()) {
        if (showErrors)
            QMessageBox::warning(this, QStringLiteral("Ошибка"), QStringLiteral("Нет допустимых IP-адресов в указанном диапазоне."));
        return {};
    }
    QString prefix = m_prefix->text().trimmed();
    if (prefix.isEmpty())
        prefix = QStringLiteral("host");
    QList<QJsonObject> out;
    int index = 1;
    for (const QString &ip : *ips) {
        QJsonObject device{{QStringLiteral("name"), QStringLiteral("%1-%2").arg(prefix).arg(index++)},
                           {QStringLiteral("host"), ip}};
        if (m_port->value() != m_data->sshPort())
            device.insert(QStringLiteral("port"), m_port->value());
        if (!m_credential->currentIid().isEmpty())
            device.insert(QStringLiteral("credential_iid"), m_credential->currentIid());
        out.append(device);
    }
    return out;
}

} // namespace dno
