#include "ui/commands/paramsdialog.h"

#include "ui/common/icons.h"

#include <QAbstractScrollArea>
#include <QDialogButtonBox>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QScrollArea>
#include <QVBoxLayout>

#include <algorithm>

namespace dno {

ParameterInputDialog::ParameterInputDialog(const QStringList &parameters, QWidget *parent) : QDialog(parent)
{
    setSizeGripEnabled(true);
    setWindowTitle(QStringLiteral("Введите значения параметров"));
    setMinimumWidth(400);
    // Предел роста, дальше - прокрутка внутри.
    setMaximumSize(600, 500);
    for (int i = 0; i < parameters.size(); ++i)
        m_parameters.insert(QStringLiteral("param%1").arg(i + 1), parameters.at(i));

    auto *mainLayout = new QVBoxLayout(this);
    auto *scroll = new QScrollArea(this);
    scroll->setWidgetResizable(true);
    scroll->setSizeAdjustPolicy(QAbstractScrollArea::AdjustToContents);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scroll->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    scroll->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Maximum);
    scroll->setFrameShape(QFrame::NoFrame);
    auto *formWidget = new QWidget;
    auto *form = new QFormLayout(formWidget);
    form->setRowWrapPolicy(QFormLayout::WrapAllRows);

    if (m_parameters.isEmpty()) {
        form->addRow(new QLabel(QStringLiteral("В строке не найдено параметров для ввода.")));
    } else {
        // Порядок как в задаче: param2 раньше param10.
        QStringList names = m_parameters.keys();
        std::stable_sort(names.begin(), names.end(),
                         [](const QString &a, const QString &b) { return paramNumber(a) < paramNumber(b); });
        for (const QString &name : names) {
            QString description = m_parameters.value(name);
            const bool isFile = description.startsWith(QLatin1String("file:"));
            if (isFile) {
                description = description.mid(5).trimmed();
                if (description.isEmpty())
                    description = QStringLiteral("Файл");
                m_fileFields.insert(name);
            }
            auto *label = new QLabel(description + QLatin1Char(':'));
            label->setWordWrap(true);
            auto *edit = new QLineEdit;
            if (description.toCaseFolded().contains(QStringLiteral("пароль")))
                edit->setEchoMode(QLineEdit::Password);
            edit->setPlaceholderText(QStringLiteral("Значение для %1").arg(description));
            connect(edit, &QLineEdit::returnPressed, this, &ParameterInputDialog::accept);
            connect(edit, &QLineEdit::textChanged, this, &ParameterInputDialog::updateOkState);
            if (isFile) {
                auto *row = new QHBoxLayout;
                auto *browse = new QPushButton(QStringLiteral("…"));
                browse->setIcon(icons::icon(QStringLiteral("folder")));
                browse->setToolTip(QStringLiteral("Выбрать файл…"));
                browse->setAccessibleName(QStringLiteral("Выбрать файл"));
                browse->setFixedWidth(48);
                browse->setAutoDefault(false);
                connect(browse, &QPushButton::clicked, this, [this, edit] { browseFile(edit); });
                row->addWidget(edit, 1);
                row->addWidget(browse);
                form->addRow(label, row);
            } else {
                form->addRow(label, edit);
            }
            m_fields.insert(name, edit);
        }
    }
    scroll->setWidget(formWidget);
    mainLayout->addWidget(scroll);
    // Лишнее место вниз: форма прижата к верху.
    mainLayout->addStretch(1);

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    connect(buttons, &QDialogButtonBox::accepted, this, &ParameterInputDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    m_ok = buttons->button(QDialogButtonBox::Ok);
    if (m_ok) {
        m_ok->setDefault(true);
        m_ok->setAutoDefault(true);
        m_ok->setToolTip(QStringLiteral("Заполните все поля, чтобы запустить задачу"));
    }
    updateOkState();
    mainLayout->addWidget(buttons);

    if (!m_fields.isEmpty()) {
        QStringList names = m_fields.keys();
        const auto first = std::min_element(names.begin(), names.end(), [](const QString &a, const QString &b) {
            return paramNumber(a) < paramNumber(b);
        });
        m_fields.value(*first)->setFocus();
    }
    // Начальный размер под содержимое, дальше - пределы окна.
    adjustSize();
}

int ParameterInputDialog::paramNumber(const QString &name)
{
    const QString suffix = name.startsWith(QLatin1String("param")) ? name.mid(5) : name;
    bool ok = false;
    const int number = suffix.toInt(&ok);
    return ok && !suffix.isEmpty() && suffix.front().isDigit() ? number : 0;
}

QStringList ParameterInputDialog::emptyFields() const
{
    QStringList names = m_fields.keys();
    std::stable_sort(names.begin(), names.end(),
                     [](const QString &a, const QString &b) { return paramNumber(a) < paramNumber(b); });
    QStringList empty;
    for (const QString &name : names) {
        if (m_fields.value(name)->text().trimmed().isEmpty())
            empty.append(name);
    }
    return empty;
}

void ParameterInputDialog::updateOkState()
{
    if (m_ok)
        m_ok->setEnabled(emptyFields().isEmpty());
}

void ParameterInputDialog::browseFile(QLineEdit *field)
{
    const QString path = QFileDialog::getOpenFileName(this, QStringLiteral("Выбрать файл"), field->text());
    if (!path.isEmpty())
        field->setText(path);
}

void ParameterInputDialog::accept()
{
    const QStringList empty = emptyFields();
    if (!empty.isEmpty()) {
        // Enter в поле не обходит недоступную кнопку OK.
        m_fields.value(empty.first())->setFocus();
        return;
    }
    for (const QString &name : std::as_const(m_fileFields)) {
        QLineEdit *field = m_fields.value(name);
        if (!QFileInfo(field->text()).isFile()) {
            QMessageBox::warning(this, QStringLiteral("Файл не найден"), QStringLiteral("Выберите существующий файл."));
            field->setFocus();
            return;
        }
    }
    m_result = QJsonObject();
    for (auto it = m_fields.constBegin(); it != m_fields.constEnd(); ++it)
        m_result.insert(it.key(), it.value()->text());
    QDialog::accept();
}

} // namespace dno
