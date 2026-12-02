#pragma once

#include <QDialog>
#include <QJsonObject>

class QCheckBox;
class QComboBox;
class QDialogButtonBox;
class QLabel;
class QLineEdit;
class QSpinBox;
class QTabWidget;

namespace dno {

class CredentialSelector;
class CoreData;

// Окно «Редактирование устройства»:
// вкладки Основное (имя, адрес, MAC), SSH (учётные данные, порт, локаль, «Не повышать права через
// sudo»), Экран (порт VNC, источник миниатюр). После проверки окно шлёт submitted и ждёт
// ответа ядра: при отказе причина показывается строкой в окне, окно не закрывается.
class DeviceEditDialog : public QDialog
{
    Q_OBJECT

public:
    DeviceEditDialog(CoreData *data, const QJsonObject &host = {}, QWidget *parent = nullptr);

    // Поля хоста в формате hosts.json, без iid.
    QJsonObject values() const;
    // Изменённые поля для PATCH: null удаляет поле.
    QJsonObject changes() const;
    void showError(const QString &message);
    void setBusy(bool busy);
    // «OK»: проверка, предупреждение про sudo, затем submitted (открыто для тестов).
    void submit();
    // Без окна предупреждения (тесты): ответ на вопрос про sudo задан заранее.
    void setSudoWarningAnswer(int answer) { m_sudoAnswer = answer; }

    QLineEdit *nameEdit() const { return m_name; }
    QLineEdit *hostEdit() const { return m_host; }
    QLineEdit *macEdit() const { return m_mac; }
    QSpinBox *portSpin() const { return m_port; }
    QComboBox *localeCombo() const { return m_locale; }
    QCheckBox *noSudoCheck() const { return m_noSudo; }
    QSpinBox *vncPortSpin() const { return m_vncPort; }
    QComboBox *thumbnailCombo() const { return m_thumbnail; }
    CredentialSelector *credentialSelector() const { return m_credential; }
    QTabWidget *tabs() const { return m_tabs; }
    QLabel *errorLabel() const { return m_error; }

    static QStringList standardLocales();

signals:
    void submitted();

private:
    QJsonObject m_original;
    CoreData *m_data;
    QTabWidget *m_tabs;
    QWidget *m_sshTab;
    QLineEdit *m_name;
    QLineEdit *m_host;
    QLineEdit *m_mac;
    CredentialSelector *m_credential;
    QSpinBox *m_port;
    QComboBox *m_locale;
    QCheckBox *m_noSudo;
    QSpinBox *m_vncPort;
    QComboBox *m_thumbnail;
    QLabel *m_error;
    QDialogButtonBox *m_buttons;
    int m_sudoAnswer = -1;
};

} // namespace dno
