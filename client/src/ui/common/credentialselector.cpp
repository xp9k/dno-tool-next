#include "ui/common/credentialselector.h"

#include "core/coreconnection.h"
#include "ui/common/coredata.h"
#include "ui/common/icons.h"

#include <QComboBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QStyledItemDelegate>
#include <QTableWidget>
#include <QToolButton>
#include <QUuid>
#include <QVBoxLayout>

#include <algorithm>
#include <memory>

namespace dno {

namespace {

constexpr int IidRole = Qt::UserRole + 5;
constexpr int PasswordRole = Qt::UserRole + 6;
const QString PasswordUnchanged = QStringLiteral("********");

// Колонка «Пароль»: маска в ячейке, реальное значение в редакторе.
class PasswordDelegate : public QStyledItemDelegate
{
public:
    using QStyledItemDelegate::QStyledItemDelegate;

    QString displayText(const QVariant &value, const QLocale &) const override
    {
        const QString text = value.toString();
        return text.isEmpty() ? QString() : QString(qMin(text.size(), qsizetype(16)), QChar(0x2022));
    }

    QWidget *createEditor(QWidget *parent, const QStyleOptionViewItem &, const QModelIndex &) const override
    {
        auto *editor = new QLineEdit(parent);
        editor->setEchoMode(QLineEdit::Password);
        return editor;
    }

    void setEditorData(QWidget *editor, const QModelIndex &index) const override
    {
        static_cast<QLineEdit *>(editor)->setText(index.data(PasswordRole).toString());
    }

    void setModelData(QWidget *editor, QAbstractItemModel *model, const QModelIndex &index) const override
    {
        const QString value = static_cast<QLineEdit *>(editor)->text();
        model->setData(index, value, PasswordRole);
        model->setData(index, value, Qt::EditRole);
    }
};

} // namespace

// --- CredentialSelector -------------------------------------------------------------------

CredentialSelector::CredentialSelector(CoreData *data, bool allowNone, const QString &noneLabel, QWidget *parent)
    : QWidget(parent), m_data(data), m_allowNone(allowNone), m_noneLabel(noneLabel)
{
    init();
}

CredentialSelector::CredentialSelector(CredentialSource *source, bool allowNone, const QString &noneLabel, QWidget *parent)
    : QWidget(parent), m_source(source), m_allowNone(allowNone), m_noneLabel(noneLabel)
{
    init();
}

QJsonArray CredentialSelector::items() const
{
    return m_source ? m_source->items() : m_data->credentials();
}

void CredentialSelector::init()
{
    auto *layout = new QHBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(2);
    m_combo = new QComboBox(this);
    m_combo->setMinimumWidth(140);
    layout->addWidget(m_combo, 1);
    m_manage = new QToolButton(this);
    m_manage->setIcon(icons::icon(QStringLiteral("menu_credentials")));
    m_manage->setProperty("dnoIconKey", QStringLiteral("menu_credentials"));
    m_manage->setToolTip(QStringLiteral("Управление учётными данными"));
    layout->addWidget(m_manage);
    connect(m_combo, &QComboBox::currentIndexChanged, this, [this] {
        if (m_suppress)
            return;
        m_desired = currentIid();
        emit changed(currentIid());
        emit picked(currentIid());
    });
    connect(m_manage, &QToolButton::clicked, this, [this] {
        std::unique_ptr<CredentialsDialog> dialog = m_source ? std::make_unique<CredentialsDialog>(m_source, this)
                                                             : std::make_unique<CredentialsDialog>(m_data, this);
        dialog->exec();
        refresh();
        emit changed(currentIid());
    });
    if (m_source)
        connect(m_source, &CredentialSource::changed, this, &CredentialSelector::refresh);
    else
        connect(m_data, &CoreData::credentialsChanged, this, &CredentialSelector::refresh);
    refresh();
}

QString CredentialSelector::currentIid() const
{
    return m_combo->currentData().toString();
}

void CredentialSelector::setCurrentIid(const QString &iid)
{
    m_desired = iid;
    m_suppress = true;
    int index = m_combo->findData(iid);
    if (iid.isEmpty() || index < 0)
        index = 0;
    m_combo->setCurrentIndex(m_combo->count() ? index : -1);
    m_suppress = false;
}

void CredentialSelector::refresh()
{
    const QString current = m_desired;
    m_suppress = true;
    m_combo->clear();
    if (m_allowNone)
        m_combo->addItem(m_noneLabel, QString());
    for (const QJsonValue &value : items()) {
        const QJsonObject item = value.toObject();
        m_combo->addItem(CoreData::credentialLabel(item, QStringLiteral("(без имени)")),
                         item.value(QStringLiteral("iid")).toString());
    }
    m_suppress = false;
    setCurrentIid(current);
}

void CredentialSelector::setNoneLabel(const QString &label)
{
    m_noneLabel = label;
    if (m_allowNone && m_combo->count())
        m_combo->setItemText(0, label);
}

// --- CredentialsDialog ------------------------------------------------------------------

CredentialsDialog::CredentialsDialog(CoreData *data, QWidget *parent) : QDialog(parent), m_data(data)
{
    setWindowTitle(QStringLiteral("Данные для входа"));
    init(QStringLiteral("Учётные данные (логин/пароль) для SSH-подключений.\n"
                        "Дважды кликните по ячейке для редактирования. Пароль хранится "
                        "в базе ядра в зашифрованном виде."));
}

CredentialsDialog::CredentialsDialog(CredentialSource *source, QWidget *parent) : QDialog(parent), m_source(source)
{
    setWindowTitle(source->title());
    init(source->hint());
}

void CredentialsDialog::init(const QString &hintText)
{
    setSizeGripEnabled(true);
    setMinimumWidth(560);
    setMinimumHeight(320);
    auto *layout = new QVBoxLayout(this);
    auto *hint = new QLabel(hintText);
    hint->setWordWrap(true);
    hint->setStyleSheet(QStringLiteral("color: gray;"));
    layout->addWidget(hint);

    m_table = new QTableWidget(0, 3);
    m_table->setHorizontalHeaderLabels({QStringLiteral("Имя"), QStringLiteral("Логин"), QStringLiteral("Пароль")});
    for (int col = 0; col < 3; ++col)
        m_table->horizontalHeader()->setSectionResizeMode(col, QHeaderView::Stretch);
    m_table->verticalHeader()->setVisible(false);
    m_table->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_table->setItemDelegateForColumn(2, new PasswordDelegate(this));
    layout->addWidget(m_table, 1);

    m_add = new QPushButton(QStringLiteral("Добавить"));
    m_delete = new QPushButton(QStringLiteral("Удалить"));
    m_save = new QPushButton(QStringLiteral("Сохранить"));
    m_close = new QPushButton(QStringLiteral("Закрыть"));
    auto *bottom = new QHBoxLayout;
    bottom->addWidget(m_add);
    bottom->addWidget(m_delete);
    bottom->addStretch(1);
    bottom->addWidget(m_save);
    bottom->addWidget(m_close);
    layout->addLayout(bottom);

    connect(m_add, &QPushButton::clicked, this, [this] {
        addRow(QUuid::createUuid().toString(QUuid::Id128), {}, {}, {});
        const int last = m_table->rowCount() - 1;
        m_table->selectRow(last);
        m_table->editItem(m_table->item(last, 0));
    });
    connect(m_delete, &QPushButton::clicked, this, [this] {
        QList<int> rows;
        for (const QModelIndex &index : m_table->selectionModel()->selectedRows())
            rows.append(index.row());
        std::sort(rows.begin(), rows.end(), std::greater<int>());
        for (int row : rows)
            m_table->removeRow(row);
    });
    connect(m_save, &QPushButton::clicked, this, &CredentialsDialog::save);
    connect(m_close, &QPushButton::clicked, this, &QDialog::accept);
    load();
}

void CredentialsDialog::addRow(const QString &iid, const QString &name, const QString &login,
                               const QString &password, int maskLength)
{
    const int row = m_table->rowCount();
    m_table->insertRow(row);
    auto *nameItem = new QTableWidgetItem(name);
    nameItem->setData(IidRole, iid);
    // Текст ячейки только для маски (делегат рисует точки по его длине), значение - PasswordRole.
    auto *passwordItem = new QTableWidgetItem(maskLength >= 0 ? QString(maskLength, QLatin1Char('*')) : password);
    passwordItem->setData(PasswordRole, password);
    m_table->setItem(row, 0, nameItem);
    m_table->setItem(row, 1, new QTableWidgetItem(login));
    m_table->setItem(row, 2, passwordItem);
}

void CredentialsDialog::load()
{
    m_table->setRowCount(0);
    const QJsonArray items = m_source ? m_source->items() : m_data->credentials();
    for (const QJsonValue &value : items) {
        const QJsonObject item = value.toObject();
        const QString iid = item.value(QStringLiteral("iid")).toString();
        const QString name = item.value(QStringLiteral("name")).toString();
        const QString login = item.value(QStringLiteral("login")).toString();
        // Черновик мастера хранит введённый пароль до «Готово»: он показывается как есть.
        const QString typed = item.value(QStringLiteral("secret")).toString();
        if (!typed.isEmpty() && typed != PasswordUnchanged) {
            addRow(iid, name, login, typed);
            continue;
        }
        const bool hasSecret = item.value(QStringLiteral("has_secret")).toBool();
        const int length = item.value(QStringLiteral("secret_length")).toInt(int(PasswordUnchanged.size()));
        addRow(iid, name, login, hasSecret ? PasswordUnchanged : QString(), hasSecret ? length : -1);
    }
}

QJsonArray CredentialsDialog::collect() const
{
    QJsonArray out;
    for (int row = 0; row < m_table->rowCount(); ++row) {
        const QTableWidgetItem *name = m_table->item(row, 0);
        if (!name)
            continue;
        const QTableWidgetItem *login = m_table->item(row, 1);
        const QTableWidgetItem *password = m_table->item(row, 2);
        out.append(QJsonObject{
            {QStringLiteral("iid"), name->data(IidRole).toString()},
            {QStringLiteral("name"), name->text().trimmed()},
            {QStringLiteral("login"), login ? login->text().trimmed() : QString()},
            {QStringLiteral("secret"), password ? password->data(PasswordRole).toString() : QString()},
        });
    }
    return out;
}

void CredentialsDialog::save()
{
    if (m_source) {
        m_source->save(collect(), this, [this](bool ok, const QString &message) {
            if (!ok) {
                QMessageBox::critical(this, QStringLiteral("Ошибка"),
                                      QStringLiteral("Не удалось сохранить учётные данные.\n%1").arg(message));
                return;
            }
            load();
            emit saved();
            QMessageBox::information(this, QStringLiteral("Сохранение"), m_source->savedMessage());
        });
        return;
    }
    if (m_data->isDraft()) {
        // Мастер настройки: учётные данные - черновик, в базу ядра они попадут на «Готово».
        QJsonArray items;
        for (const QJsonValue &value : collect()) {
            QJsonObject item = value.toObject();
            if (item.value(QStringLiteral("iid")).toString().isEmpty())
                item.insert(QStringLiteral("iid"), QUuid::createUuid().toString(QUuid::Id128));
            const QString secret = item.value(QStringLiteral("secret")).toString();
            const std::optional<QJsonObject> previous = m_data->credential(item.value(QStringLiteral("iid")).toString());
            const bool unchanged = secret == PasswordUnchanged;
            item.insert(QStringLiteral("has_secret"),
                        unchanged ? previous && previous->value(QStringLiteral("has_secret")).toBool() : !secret.isEmpty());
            item.insert(QStringLiteral("secret_length"),
                        unchanged && previous ? previous->value(QStringLiteral("secret_length")).toInt() : int(secret.size()));
            if (unchanged && previous && previous->contains(QStringLiteral("secret")))
                item.insert(QStringLiteral("secret"), previous->value(QStringLiteral("secret")));
            items.append(item);
        }
        QJsonObject set = m_data->credentialSet();
        set.insert(QStringLiteral("items"), items);
        // Удалённые учётные данные по умолчанию перестают быть выбранными.
        const QString defaultIid = set.value(QStringLiteral("default_iid")).toString();
        if (!defaultIid.isEmpty() && !std::any_of(items.begin(), items.end(), [&](const QJsonValue &v) {
                return v.toObject().value(QStringLiteral("iid")).toString() == defaultIid;
            }))
            set.insert(QStringLiteral("default_iid"), QJsonValue());
        m_data->setCredentials(set);
        load();
        emit saved();
        QMessageBox::information(this, QStringLiteral("Сохранение"), QStringLiteral("Данные для входа сохранены."));
        return;
    }
    m_data->connection()->request(
        QByteArrayLiteral("PUT"), QStringLiteral("/credentials"), QJsonObject{{QStringLiteral("items"), collect()}},
        {{QStringLiteral("scope"), CoreData::HostsScope}}, this, [this](const ApiResult &result) {
            if (!result.ok) {
                QMessageBox::critical(this, QStringLiteral("Ошибка"),
                                      QStringLiteral("Не удалось сохранить учётные данные.\n%1").arg(result.message));
                return;
            }
            m_data->setCredentials(result.object());
            load();
            emit saved();
            QMessageBox::information(this, QStringLiteral("Сохранение"), QStringLiteral("Данные для входа сохранены."));
        });
}

} // namespace dno
