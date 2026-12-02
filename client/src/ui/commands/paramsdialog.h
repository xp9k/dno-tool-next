#pragma once

#include <QDialog>
#include <QJsonObject>
#include <QMap>
#include <QSet>
#include <QStringList>

class QLineEdit;
class QPushButton;

namespace dno {

// Ввод значений параметров задачи %paramN%. Описание «file:...» - поле с выбором файла,
// «пароль» в описании - скрытый ввод. OK доступна, только когда всё заполнено.
class ParameterInputDialog : public QDialog
{
    Q_OBJECT

public:
    explicit ParameterInputDialog(const QStringList &parameters, QWidget *parent = nullptr);

    // Значения после OK: {"param1": "...", ...}.
    QJsonObject data() const { return m_result; }
    QLineEdit *field(const QString &name) const { return m_fields.value(name); }
    QPushButton *okButton() const { return m_ok; }

    void accept() override;

private:
    static int paramNumber(const QString &name);
    QStringList emptyFields() const;
    void updateOkState();
    void browseFile(QLineEdit *field);

    QMap<QString, QString> m_parameters;
    QMap<QString, QLineEdit *> m_fields;
    QSet<QString> m_fileFields;
    QPushButton *m_ok = nullptr;
    QJsonObject m_result;
};

} // namespace dno
