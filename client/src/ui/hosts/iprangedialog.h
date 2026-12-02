#pragma once

#include <QDialog>
#include <QJsonObject>
#include <QList>

class QLabel;
class QLineEdit;
class QSpinBox;

namespace dno {

class CredentialSelector;
class CoreData;

// Окно «Добавить диапазон IP»: диапазон, префикс
// имени, порт, учётные данные, счётчик «Будет добавлено устройств: N». Не больше 1024 адресов.
class IpRangeDialog : public QDialog
{
    Q_OBJECT

public:
    explicit IpRangeDialog(CoreData *data, QWidget *parent = nullptr);

    // Хосты в формате hosts.json; пустой список при ошибке (сообщение уже показано,
    // если showErrors). Имена «префикс-1», «префикс-2», ...
    QList<QJsonObject> devices(bool showErrors = true);

    QLineEdit *rangeEdit() const { return m_range; }
    QLineEdit *prefixEdit() const { return m_prefix; }
    QSpinBox *portSpin() const { return m_port; }
    QLabel *countLabel() const { return m_count; }
    CredentialSelector *credentialSelector() const { return m_credential; }

private:
    void updateCount();

    CoreData *m_data;
    QLineEdit *m_range;
    QLineEdit *m_prefix;
    QSpinBox *m_port;
    CredentialSelector *m_credential;
    QLabel *m_count;
};

} // namespace dno
