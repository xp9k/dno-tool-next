#include "ui/setup/setupwizardremote.h"

#include "core/coreconnection.h"
#include "protocol/setup.h"
#include "ui/common/centeredcheck.h"
#include "ui/common/credentialselector.h"
#include "ui/common/coredata.h"
#include "ui/main/devicetree.h"
#include "ui/common/icons.h"

#include <QAbstractItemView>
#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QComboBox>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDialog>
#include <QDir>
#include <QEvent>
#include <QEventLoop>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QItemSelectionModel>
#include <QStandardItemModel>

#include <functional>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPainter>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QRegularExpression>
#include <QScrollArea>
#include <QScrollBar>
#include <QSplitter>
#include <QStyledItemDelegate>
#include <QTabWidget>
#include <QTableWidget>
#include <QTimer>
#include <QVBoxLayout>

namespace dno {

namespace {

const QString SecretFromCredential = QStringLiteral("********");
// Ячейка пароля учётной записи: учётные данные, чей сохранённый пароль подставит ядро, и текст-заглушка.
constexpr int CredentialIidRole = Qt::UserRole + 1;
constexpr int CredentialTextRole = Qt::UserRole + 2;

// Сервисы удалённой установки в порядке колонок и их подписи.
const QList<QPair<QString, QString>> &remoteServices()
{
    static const QList<QPair<QString, QString>> services{
        {QStringLiteral("prepare"), QStringLiteral("Подготовка")},
        {QStringLiteral("ssh"), QStringLiteral("SSH")},
        {QStringLiteral("packages"), QStringLiteral("Пакеты")},
        {QStringLiteral("veyon"), QStringLiteral("Veyon")},
        {QStringLiteral("vnc"), QStringLiteral("VNC")},
        {QStringLiteral("agent"), QStringLiteral("Агент")},
    };
    return services;
}

QString serviceLabel(const QString &key)
{
    for (const auto &[service, label] : remoteServices()) {
        if (service == key)
            return label;
    }
    return key;
}

const QList<QPair<QString, QString>> &permitChoices()
{
    static const QList<QPair<QString, QString>> choices{
        {QStringLiteral("prohibit-password"), QStringLiteral("только по ключу")},
        {QStringLiteral("yes"), QStringLiteral("по ключу и паролю")},
    };
    return choices;
}

// Запрос к ядру с ожиданием ответа (проверки перед переходом со страницы).
ApiResult syncRequest(CoreConnection *connection, const QByteArray &method, const QString &path, const QJsonValue &body,
                      QObject *context)
{
    ApiResult reply;
    bool done = false;
    QEventLoop loop;
    auto callback = [&reply, &done, &loop](const ApiResult &result) {
        reply = result;
        done = true;
        loop.quit();
    };
    if (method == "GET")
        connection->get(path, context, callback);
    else
        connection->request(method, path, body, {}, context, callback);
    if (!done)
        loop.exec();
    return reply;
}

// Пароль в обычной ячейке таблицы: при показе и в редакторе - точки, пока не включено
// «Показать пароли». В ячейке хранится сам пароль.
class PasswordDelegate : public QStyledItemDelegate
{
public:
    explicit PasswordDelegate(QAbstractItemView *view) : QStyledItemDelegate(view), m_view(view) {}

    void setVisible(bool visible)
    {
        m_visible = visible;
        m_view->viewport()->update();
    }

    QString displayText(const QVariant &value, const QLocale &locale) const override
    {
        const QString text = QStyledItemDelegate::displayText(value, locale);
        if (m_visible || text.isEmpty())
            return text;
        const QChar mask(m_view->style()->styleHint(QStyle::SH_LineEdit_PasswordCharacter, nullptr, m_view));
        return QString(text.size(), mask);
    }

    QWidget *createEditor(QWidget *parent, const QStyleOptionViewItem &option, const QModelIndex &index) const override
    {
        QWidget *editor = QStyledItemDelegate::createEditor(parent, option, index);
        if (auto *edit = qobject_cast<QLineEdit *>(editor))
            edit->setEchoMode(m_visible ? QLineEdit::Normal : QLineEdit::Password);
        return editor;
    }

private:
    QAbstractItemView *m_view;
    bool m_visible = false;
};

} // namespace

QJsonObject wizardCredentialsBody(CoreData *draft, const QString &defaultIid)
{
    QJsonArray items;
    for (const QJsonValue &value : draft->credentials()) {
        const QJsonObject credential = value.toObject();
        QJsonObject item{{QStringLiteral("iid"), credential.value(QStringLiteral("iid"))},
                         {QStringLiteral("name"), credential.value(QStringLiteral("name"))},
                         {QStringLiteral("login"), credential.value(QStringLiteral("login"))}};
        // Пароль: введённый в мастере, прежний («********») или без пароля.
        if (credential.contains(QStringLiteral("secret")))
            item.insert(QStringLiteral("secret"), credential.value(QStringLiteral("secret")));
        else
            item.insert(QStringLiteral("secret"),
                        credential.value(QStringLiteral("has_secret")).toBool() ? QStringLiteral("********") : QString());
        items.append(item);
    }
    return {{QStringLiteral("items"), items}, {QStringLiteral("default_iid"), defaultIid}};
}

// --- Отчёт -------------------------------------------------------------------------------------

namespace installreport {

namespace {
constexpr int IconSize = 16;
constexpr int ShortLimit = 160;

bool isProblem(int code)
{
    return code == ResultError || code == ResultAbort;
}

bool isDone(int code)
{
    return code == ResultSuccess || code == ResultIgnore;
}

QString iconHtml(const QString &key)
{
    return QStringLiteral("<img src=\"icon:%1\" width=\"%2\" height=\"%2\">").arg(key.toHtmlEscaped()).arg(IconSize);
}

QString entryHtml(const QString &service, const QString &label, int code, const QString &output, const QSet<QString> &expanded)
{
    const QString status = code >= 0 ? statusText(code) : QStringLiteral("ожидание");
    const QString shortText = shortLine(output, code);
    QString html = QStringLiteral("<a name=\"%1\"></a><p style=\"margin-top:6px; margin-bottom:0\">%2 <b>%3</b> - %4")
                       .arg(service.toHtmlEscaped(), iconHtml(code >= 0 ? statusIcon(code) : QStringLiteral("result_pending")),
                            label.toHtmlEscaped(), status.toHtmlEscaped());
    if (!shortText.isEmpty())
        html += QStringLiteral(" · ") + shortText.toHtmlEscaped();
    const QString full = output.trimmed();
    if (!full.isEmpty() && full != shortText)
        html += QStringLiteral(" <a href=\"toggle:%1\">%2</a>")
                    .arg(service.toHtmlEscaped(), expanded.contains(service) ? QStringLiteral("скрыть") : QStringLiteral("подробнее"));
    html += QStringLiteral("</p>");
    if (!full.isEmpty() && full != shortText && expanded.contains(service))
        html += QStringLiteral("<p style=\"margin-left:22px; margin-top:2px; margin-bottom:0; white-space:pre-wrap; "
                               "font-family:monospace\">%1</p>")
                    .arg(full.toHtmlEscaped());
    return html;
}
} // namespace

QString statusIcon(int code)
{
    switch (code) {
    case ResultSuccess:
        return QStringLiteral("result_success");
    case ResultError:
        return QStringLiteral("result_failure");
    case ResultIgnore:
        return QStringLiteral("result_skip");
    case ResultAbort:
        return QStringLiteral("result_cancelled");
    case ResultWaiting:
        return QStringLiteral("result_pending");
    default:
        return {};
    }
}

QString statusText(int code)
{
    switch (code) {
    case ResultSuccess:
        return QStringLiteral("Успех");
    case ResultError:
        return QStringLiteral("Неудача");
    case ResultIgnore:
        return QStringLiteral("Пропуск");
    case ResultAbort:
        return QStringLiteral("Отмена");
    case ResultWaiting:
        return QStringLiteral("Ожидает готовности");
    default:
        return {};
    }
}

QString shortLine(const QString &output, int code)
{
    QStringList lines;
    for (const QString &line : output.split(QLatin1Char('\n'))) {
        if (!line.trimmed().isEmpty())
            lines.append(line.trimmed());
    }
    if (lines.isEmpty())
        return {};
    const QString line = isProblem(code) ? lines.constLast() : lines.constFirst();
    return line.size() <= ShortLimit ? line : line.left(ShortLimit - 1) + QStringLiteral("…");
}

QPair<QString, QString> hostStatus(const QList<int> &codes)
{
    if (codes.contains(ResultError))
        return {QStringLiteral("Ошибки"), QStringLiteral("result_failure")};
    if (codes.contains(ResultAbort))
        return {QStringLiteral("Отменено"), QStringLiteral("result_cancelled")};
    const bool allDone = !codes.isEmpty() && std::all_of(codes.begin(), codes.end(), isDone);
    if (!allDone) {
        if (std::any_of(codes.begin(), codes.end(), isDone))
            return {QStringLiteral("Выполняется"), QStringLiteral("result_executing")};
        return {QStringLiteral("Ожидание"), QStringLiteral("result_pending")};
    }
    return {QStringLiteral("Успешно"), QStringLiteral("result_success")};
}

static QList<int> codesFor(const HostEntry &entry, const QList<QPair<QString, QString>> &services)
{
    QList<int> codes;
    for (const auto &[key, label] : services)
        codes.append(entry.codes.value(key, -1));
    return codes;
}

QString detailsHtml(const HostEntry &entry, const QList<QPair<QString, QString>> &services, const QSet<QString> &expanded,
                    bool showSuccesses)
{
    const auto [status, icon] = hostStatus(codesFor(entry, services));
    const QString address = !entry.host.isEmpty() && entry.host != entry.name
                                ? QStringLiteral(" <span style=\"color:gray\">%1</span>").arg(entry.host.toHtmlEscaped())
                                : QString();
    QString html = QStringLiteral("<p>%1 <b>%2</b>%3 - %4</p>").arg(iconHtml(icon), entry.name.toHtmlEscaped(), address, status);
    struct Item {
        QString key, label;
        int code;
    };
    QList<Item> problems, waiting, done;
    for (const auto &[key, label] : services) {
        const int code = entry.codes.value(key, -1);
        (isProblem(code) ? problems : isDone(code) ? done : waiting).append({key, label, code});
    }
    for (const Item &item : problems + waiting)
        html += entryHtml(item.key, item.label, item.code, entry.outputs.value(item.key), expanded);
    if (!done.isEmpty()) {
        if (!problems.isEmpty() || !waiting.isEmpty())
            html += QStringLiteral("<p style=\"margin-top:8px; margin-bottom:0\">%1 Выполнено: %2 - <a href=\"toggle:successes\">%3</a></p>")
                        .arg(iconHtml(QStringLiteral("result_success")))
                        .arg(done.size())
                        .arg(showSuccesses ? QStringLiteral("свернуть") : QStringLiteral("показать"));
        if (showSuccesses || (problems.isEmpty() && waiting.isEmpty())) {
            for (const Item &item : done)
                html += entryHtml(item.key, item.label, item.code, entry.outputs.value(item.key), expanded);
        }
    }
    QStringList footer;
    if (!entry.info.isEmpty())
        footer << QStringLiteral("Подключение: <a href=\"toggle:_info\">%1</a>")
                      .arg(expanded.contains(QStringLiteral("_info")) ? QStringLiteral("скрыть") : QStringLiteral("показать"));
    footer << QStringLiteral("<a href=\"log:open\">полный журнал хоста</a>");
    html += QStringLiteral("<p style=\"margin-top:10px; color:gray\">%1</p>").arg(footer.join(QStringLiteral(" · ")));
    if (!entry.info.isEmpty() && expanded.contains(QStringLiteral("_info")))
        html += QStringLiteral("<p style=\"margin-left:22px; margin-top:0; white-space:pre-wrap; font-family:monospace\">%1</p>")
                    .arg(entry.info.join(QLatin1Char('\n')).toHtmlEscaped());
    return html;
}

QString textReport(const QList<HostEntry> &hosts, const QList<QPair<QString, QString>> &services)
{
    QStringList lines;
    for (const HostEntry &entry : hosts) {
        lines << QString() << QStringLiteral("%1 (%2) - %3").arg(entry.name, entry.host, hostStatus(codesFor(entry, services)).first);
        for (const auto &[key, label] : services) {
            const int code = entry.codes.value(key, -1);
            lines << QStringLiteral("[%1] %2").arg(label, code >= 0 ? statusText(code) : QStringLiteral("ожидание"));
            if (!entry.outputs.value(key).isEmpty())
                lines << entry.outputs.value(key).trimmed();
        }
        if (!entry.info.isEmpty()) {
            lines << QStringLiteral("[Подключение]");
            lines << entry.info;
        }
    }
    return lines.join(QLatin1Char('\n')).trimmed() + QLatin1Char('\n');
}

} // namespace installreport

QVariant ReportView::loadResource(int type, const QUrl &name)
{
    if (name.scheme() == QLatin1String("icon"))
        return icons::icon(name.path()).pixmap(QSize(16, 16), devicePixelRatioF());
    return QTextBrowser::loadResource(type, name);
}

// --- Подготовка ----------------------------------------------------------------------------------

WizardPreparePage::WizardPreparePage(CoreConnection *connection, CoreData *draft, QWidget *parent)
    : WizardPage(parent), m_connection(connection), m_draft(draft)
{
    auto *outer = new QVBoxLayout(this);
    outer->setContentsMargins(12, 12, 12, 12);
    outer->setSpacing(8);
    outer->addWidget(wizardHint(QStringLiteral(
        "Для устройств с заводским образом: вход под учётной записью с sudo (например, teacher), создание учётных "
        "записей, пароль root, открытые ключи для входа, разрешение входа root по SSH.\n"
        "Подготовка выполняется на шаге «Установка» первой, под учётной записью не root - всегда через sudo: ей нужны "
        "права root. Остальные сервисы хоста ставятся уже с данными для входа после подготовки; если подготовка не "
        "удалась, хост пропускается.")));
    auto *scroll = new QScrollArea;
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    auto *body = new QWidget;
    auto *layout = new QVBoxLayout(body);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(10);
    scroll->setWidget(body);
    outer->addWidget(scroll, 1);

    // Учётные данные.
    auto *credentialsBox = new QGroupBox(QStringLiteral("Подключение к хостам"));
    m_credentialsForm = new QFormLayout(credentialsBox);
    m_connect = new CredentialSelector(draft, true, QStringLiteral("(наследовать глобальные)"), credentialsBox);
    m_connect->setToolTip(QStringLiteral(
        "Заводская учётная запись с правами sudo (например, teacher): под ней выполняется подготовка, не под root - "
        "всегда через sudo. Пароль из учётных данных используется для входа и для sudo.\n"
        "«Как у хоста» - учётные данные из колонки «Данные для входа» шага «Хосты», у хоста без своих учётных данных - "
        "учётные данные по умолчанию."));
    m_credentialsForm->addRow(QStringLiteral("Данные для входа при подготовке:"), m_connect);
    // Учётные данные «после»: обычно учётные данные по умолчанию шага «Хосты» (видны
    // строкой); свои - только с галочкой «Другие».
    auto *afterRow = new QWidget(credentialsBox);
    auto *afterLayout = new QHBoxLayout(afterRow);
    afterLayout->setContentsMargins(0, 0, 0, 0);
    m_afterDefaultLabel = new QLabel(afterRow);
    m_afterDefaultLabel->setToolTip(QStringLiteral(
        "Под ними проверяется вход и ставятся остальные сервисы. Подготовленные хосты остаются без своих учётных данных "
        "и берут учётные данные по умолчанию шага «Хосты»."));
    afterLayout->addWidget(m_afterDefaultLabel, 1);
    m_after = new CredentialSelector(draft, false, QString(), afterRow);
    m_after->setToolTip(QStringLiteral(
        "Под ними проверяется вход и ставятся остальные сервисы; при «Готово» они записываются подготовленным хостам в "
        "колонку «Данные для входа» - только тем, где подготовка и проверочный вход прошли.\n"
        "Если такой учётной записи нет на хосте, нажмите «Добавить» под таблицей учётных записей: строка добавится с "
        "логином и паролем этих учётных данных."));
    m_after->setVisible(false);
    afterLayout->addWidget(m_after, 1);
    m_afterOther = new QCheckBox(QStringLiteral("Другие"), afterRow);
    m_afterOther->setToolTip(QStringLiteral("Выбрать для входа после подготовки учётные данные, отличные от учётных данных по умолчанию"));
    afterLayout->addWidget(m_afterOther);
    m_credentialsForm->addRow(QStringLiteral("Данные для входа после подготовки:"), afterRow);
    // Под выбранными учётными данными «после»; видна только с галочкой «Другие».
    m_afterDefault = new QCheckBox(QStringLiteral("Использовать эти данные в дальнейшем по умолчанию"), credentialsBox);
    m_afterDefault->setToolTip(QStringLiteral(
        "При «Готово» эти учётные данные станут учётными данными по умолчанию программы, подготовленные хосты будут их "
        "наследовать (свои учётные данные хоста снимаются).\n"
        "Подключение на шаге «Установка» это не меняет: до сохранения учётные данные по умолчанию остаются теми, что "
        "выбраны на шаге «Хосты»."));
    m_credentialsForm->addRow(QString(), m_afterDefault);
    m_credentialsForm->setRowVisible(m_afterDefault, false);
    layout->addWidget(credentialsBox);

    // Учётные записи.
    auto *accountsBox = new QGroupBox(QStringLiteral("Учётные записи"));
    auto *accountsLayout = new QVBoxLayout(accountsBox);
    accountsLayout->addWidget(wizardHint(QStringLiteral(
        "Новые создаются, у существующих меняется пароль. Флажок sudo добавляет в группу wheel (или sudo), «без пароля» - "
        "вдобавок sudo без запроса пароля (/etc/sudoers.d). Снятые флажки права не отбирают.")));
    m_accounts = new QTableWidget(0, 4, accountsBox);
    m_accounts->setHorizontalHeaderLabels({QStringLiteral("Логин"), QStringLiteral("Пароль"), QStringLiteral("sudo"),
                                           QStringLiteral("без пароля")});
    m_accounts->horizontalHeaderItem(3)->setToolTip(
        QStringLiteral("sudo не спрашивает пароль: учётным данным этой учётной записи пароль не нужен, если вход по ключу"));
    QHeaderView *header = m_accounts->horizontalHeader();
    header->setSectionResizeMode(0, QHeaderView::Stretch);
    header->setSectionResizeMode(1, QHeaderView::Stretch);
    header->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    header->setSectionResizeMode(3, QHeaderView::ResizeToContents);
    m_accounts->setItemDelegateForColumn(1, new PasswordDelegate(m_accounts));
    auto *delegate = new CenteredCheckDelegate(m_accounts);
    m_accounts->setItemDelegateForColumn(2, delegate);
    m_accounts->setItemDelegateForColumn(3, delegate);
    m_accounts->verticalHeader()->setVisible(false);
    m_accounts->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_accounts->setMinimumHeight(80);
    m_accounts->setMaximumHeight(107);
    accountsLayout->addWidget(m_accounts);
    auto *buttons = new QHBoxLayout;
    m_addAccount = new QPushButton(QStringLiteral("Добавить"), accountsBox);
    connect(m_addAccount, &QPushButton::clicked, this, &WizardPreparePage::onAddClicked);
    m_removeAccount = new QPushButton(QStringLiteral("Удалить"), accountsBox);
    connect(m_removeAccount, &QPushButton::clicked, this, [this] {
        const int row = m_accounts->currentRow();
        if (row >= 0) {
            m_accounts->removeRow(row);
            rebuildKeyUsers();
        }
    });
    buttons->addWidget(m_addAccount);
    buttons->addWidget(m_removeAccount);
    buttons->addStretch();
    m_showPasswords = new QCheckBox(QStringLiteral("Показать пароли"), accountsBox);
    connect(m_showPasswords, &QCheckBox::toggled, this, &WizardPreparePage::applyEcho);
    buttons->addWidget(m_showPasswords);
    accountsLayout->addLayout(buttons);
    layout->addWidget(accountsBox);

    // Открытые ключи: какие ключи и каким учётным записям.
    m_keyCheck = new QCheckBox(QStringLiteral("Добавить открытые ключи"), body);
    m_keyCheck->setToolTip(QStringLiteral(
        "Отмеченные открытые ключи добавляются в authorized_keys отмеченных учётных записей: после этого под ними можно "
        "входить по ключу."));
    layout->addWidget(m_keyCheck);
    m_keysFields = new QWidget(body);
    m_keysLayout = new QVBoxLayout(m_keysFields);
    // Правый отступ выравнивается по таблице учётных записей (alignKeysMargin).
    m_keysLayout->setContentsMargins(20, 0, 0, 0);
    m_keysLayout->addWidget(wizardHint(QStringLiteral(
        "Ключи из ~/.ssh этой машины; программа входит на хосты ключом, выбранным на шаге «SSH-ключи». Учётные записи - "
        "root, из связок и из таблицы выше; новые получают ключи сразу после создания.")));
    auto *lists = new QHBoxLayout;
    auto *keysColumn = new QVBoxLayout;
    keysColumn->addWidget(new QLabel(QStringLiteral("Ключи:"), m_keysFields));
    m_keys = new QListWidget(m_keysFields);
    m_keys->setMinimumHeight(60);
    m_keys->setMaximumHeight(90);
    keysColumn->addWidget(m_keys);
    lists->addLayout(keysColumn, 1);
    auto *usersColumn = new QVBoxLayout;
    usersColumn->addWidget(new QLabel(QStringLiteral("Учётные записи:"), m_keysFields));
    m_keyUsers = new QListWidget(m_keysFields);
    m_keyUsers->setMinimumHeight(60);
    m_keyUsers->setMaximumHeight(90);
    usersColumn->addWidget(m_keyUsers);
    lists->addLayout(usersColumn, 1);
    m_keysLayout->addLayout(lists);
    auto *refreshRow = new QHBoxLayout;
    auto *refresh = new QPushButton(QStringLiteral("Обновить список ключей"), m_keysFields);
    connect(refresh, &QPushButton::clicked, this, &WizardPreparePage::reloadKeys);
    refreshRow->addWidget(refresh);
    refreshRow->addStretch();
    m_keysLayout->addLayout(refreshRow);
    m_keysFields->setVisible(false);
    connect(m_keyCheck, &QCheckBox::toggled, m_keysFields, &QWidget::setVisible);
    layout->addWidget(m_keysFields);

    // Отзыв прав у заводской учётки: исключение из групп wheel и sudo последним шагом.
    m_revoke = new QCheckBox(body);
    m_revoke->setToolTip(QStringLiteral(
        "Учётная запись входа для подготовки исключается из групп wheel и sudo последним шагом подготовки. Если права "
        "выданы записью в /etc/sudoers или /etc/sudoers.d, отчёт хоста предупредит об этом."));
    layout->addWidget(m_revoke);

    // root: отдельные галочки без своей группы.
    m_rootCheck = new QCheckBox(QStringLiteral("Изменить пароль root"), body);
    layout->addWidget(m_rootCheck);
    m_rootFields = new QWidget(body);
    auto *rootForm = new QFormLayout(m_rootFields);
    rootForm->setContentsMargins(20, 0, 0, 0);
    m_rootPassword = passwordEdit(m_rootFields);
    m_rootConfirm = passwordEdit(m_rootFields);
    rootForm->addRow(QStringLiteral("Новый пароль:"), m_rootPassword);
    rootForm->addRow(QStringLiteral("Повтор пароля:"), m_rootConfirm);
    m_rootFields->setVisible(false);
    connect(m_rootCheck, &QCheckBox::toggled, m_rootFields, &QWidget::setVisible);
    layout->addWidget(m_rootFields);

    auto *permitRow = new QHBoxLayout;
    m_permitCheck = new QCheckBox(QStringLiteral("Разрешить вход root по SSH:"), body);
    m_permitCheck->setToolTip(QStringLiteral(
        "PermitRootLogin в /etc/ssh/sshd_config, root убирается из DenyUsers и из /etc/ssh/denyusers. Конфигурация "
        "проверяется sshd -T, при ошибке возвращается прежняя, denyusers тогда не меняется."));
    m_permitCombo = new QComboBox(body);
    for (const auto &[value, label] : permitChoices())
        m_permitCombo->addItem(label, value);
    m_permitCombo->setEnabled(false);
    connect(m_permitCheck, &QCheckBox::toggled, m_permitCombo, &QWidget::setEnabled);
    permitRow->addWidget(m_permitCheck);
    permitRow->addWidget(m_permitCombo);
    permitRow->addStretch();
    layout->addLayout(permitRow);
    layout->addStretch();

    connect(m_connect, &CredentialSelector::changed, this, [this] {
        updateRevokeLabel();
        rebuildKeyUsers();
    });
    connect(m_after, &CredentialSelector::changed, this, [this] {
        updateAfterDefault();
        rebuildKeyUsers();
    });
    connect(m_afterOther, &QCheckBox::toggled, this, [this](bool checked) {
        m_afterDefaultLabel->setVisible(!checked);
        m_after->setVisible(checked);
        updateAfterDefault();
        rebuildKeyUsers();
    });
    connect(m_afterDefault, &QCheckBox::toggled, this, [this](bool checked) {
        if (m_afterDefault->isEnabled())
            m_afterDefaultWanted = checked;
    });
    connect(m_accounts, &QTableWidget::itemChanged, this, [this](QTableWidgetItem *item) {
        // «Без пароля» имеет смысл только с sudo: флажки держатся согласованно.
        const int column = item->column();
        const int row = item->row();
        const bool on = item->checkState() == Qt::Checked;
        QTableWidgetItem *other = m_accounts->item(row, column == 3 ? 2 : 3);
        if (column == 3 && on && other)
            other->setCheckState(Qt::Checked);
        else if (column == 2 && !on && other)
            other->setCheckState(Qt::Unchecked);
        if (column == 0)
            rebuildKeyUsers();
    });
    connect(m_keyUsers, &QListWidget::itemChanged, this, [this](QListWidgetItem *item) {
        m_keyUserMarks.insert(item->data(Qt::UserRole).toString(), item->checkState() == Qt::Checked);
    });
    connect(m_keys, &QListWidget::itemChanged, this, [this](QListWidgetItem *item) {
        const QString name = item->data(Qt::UserRole).toString();
        if (item->checkState() == Qt::Checked)
            m_checkedKeys.insert(name);
        else
            m_checkedKeys.remove(name);
    });
    updateRevokeLabel();
}

QLineEdit *WizardPreparePage::passwordEdit(QWidget *parent)
{
    auto *edit = new QLineEdit(parent);
    const bool visible = m_showPasswords && m_showPasswords->isChecked();
    edit->setEchoMode(visible ? QLineEdit::Normal : QLineEdit::Password);
    return edit;
}

void WizardPreparePage::applyEcho(bool visible)
{
    for (QLineEdit *edit : {m_rootPassword, m_rootConfirm})
        edit->setEchoMode(visible ? QLineEdit::Normal : QLineEdit::Password);
    // Редактор ячейки, если был открыт, закрылся при щелчке по галочке (потеря фокуса).
    static_cast<PasswordDelegate *>(m_accounts->itemDelegateForColumn(1))->setVisible(visible);
}

QString WizardPreparePage::afterIid() const
{
    return m_afterOther->isChecked() ? m_after->currentIid() : QString();
}

QJsonObject WizardPreparePage::credentialById(const QString &iid) const
{
    return m_draft->credential(iid).value_or(QJsonObject());
}

QString WizardPreparePage::credentialLogin(const QString &iid) const
{
    const QString effective = iid.isEmpty() && m_ctx ? m_ctx->defaultCredentialIid : iid;
    const QJsonObject credential = credentialById(effective);
    if (credential.isEmpty())
        return {};
    const QString login = credential.value(QStringLiteral("login")).toString();
    return login.isEmpty() ? QStringLiteral("root") : login;
}

QString WizardPreparePage::globalName() const
{
    const QJsonObject credential = credentialById(m_ctx ? m_ctx->defaultCredentialIid : QString());
    if (credential.isEmpty())
        return QStringLiteral("не заданы");
    return CoreData::credentialLabel(credential);
}

QString WizardPreparePage::connectLogin() const
{
    const QJsonObject credential = credentialById(m_connect->currentIid());
    if (credential.isEmpty() || m_connect->currentIid().isEmpty())
        return {};
    const QString login = credential.value(QStringLiteral("login")).toString();
    return login.isEmpty() ? QStringLiteral("root") : login;
}

void WizardPreparePage::addAccount(const QString &login, const QString &password, bool admin, bool nopasswd,
                                   const QString &credentialIid)
{
    const QSignalBlocker blocker(m_accounts);
    const int row = m_accounts->rowCount();
    m_accounts->insertRow(row);
    auto *loginItem = new QTableWidgetItem(login);
    m_accounts->setItem(row, 0, loginItem);
    auto *passwordItem = new QTableWidgetItem(password);
    // Пароль учётных данных, которого окно не знает: ядро подставит его, пока ячейку не правили.
    if (!credentialIid.isEmpty()) {
        passwordItem->setData(CredentialIidRole, credentialIid);
        passwordItem->setData(CredentialTextRole, password);
    }
    m_accounts->setItem(row, 1, passwordItem);
    auto *check = new QTableWidgetItem;
    check->setFlags(Qt::ItemIsUserCheckable | Qt::ItemIsEnabled);
    check->setCheckState(admin ? Qt::Checked : Qt::Unchecked);
    m_accounts->setItem(row, 2, check);
    auto *free = new QTableWidgetItem;
    free->setFlags(Qt::ItemIsUserCheckable | Qt::ItemIsEnabled);
    free->setCheckState(nopasswd && admin ? Qt::Checked : Qt::Unchecked);
    m_accounts->setItem(row, 3, free);
    rebuildKeyUsers();
}

void WizardPreparePage::onAddClicked()
{
    // Пока логина учётных данных «после» (не root) нет в таблице, «Добавить» вставляет
    // его с паролем из учётных данных и флажками: sudo - всегда (остальные сервисы идут
    // под ним через sudo), «без пароля» - если в учётных данных нет пароля. Дальше -
    // пустые строки.
    const QJsonObject after = credentialById(afterIid().isEmpty() && m_ctx ? m_ctx->defaultCredentialIid : afterIid());
    if (!after.isEmpty()) {
        QString login = after.value(QStringLiteral("login")).toString();
        if (login.isEmpty())
            login = QStringLiteral("root");
        QSet<QString> present;
        for (int row = 0; row < m_accounts->rowCount(); ++row) {
            if (QTableWidgetItem *item = m_accounts->item(row, 0))
                present.insert(item->text().trimmed());
        }
        if (login != QLatin1String("root") && !present.contains(login)) {
            const bool typed = after.contains(QStringLiteral("secret"));
            const QString password = after.value(QStringLiteral("secret")).toString();
            const bool hasPassword = typed ? !password.isEmpty() && password != SecretFromCredential
                                           : after.value(QStringLiteral("has_secret")).toBool();
            if (typed && password != SecretFromCredential)
                addAccount(login, password, true, !hasPassword);
            else
                addAccount(login, hasPassword ? SecretFromCredential : QString(), true, !hasPassword,
                           hasPassword ? after.value(QStringLiteral("iid")).toString() : QString());
            return;
        }
    }
    addAccount();
}

QJsonArray WizardPreparePage::accountRows() const
{
    QJsonArray rows;
    for (int row = 0; row < m_accounts->rowCount(); ++row) {
        QTableWidgetItem *loginItem = m_accounts->item(row, 0);
        QTableWidgetItem *passwordItem = m_accounts->item(row, 1);
        const QString login = loginItem ? loginItem->text().trimmed() : QString();
        const QString password = passwordItem ? passwordItem->text() : QString();
        if (login.isEmpty() && password.isEmpty())
            continue;
        QJsonObject account{{QStringLiteral("login"), login},
                            {QStringLiteral("admin"), m_accounts->item(row, 2)->checkState() == Qt::Checked},
                            {QStringLiteral("nopasswd"), m_accounts->item(row, 3)->checkState() == Qt::Checked}};
        const QString credentialIid = passwordItem ? passwordItem->data(CredentialIidRole).toString() : QString();
        if (!credentialIid.isEmpty() && password == passwordItem->data(CredentialTextRole).toString())
            account.insert(QStringLiteral("secret_from_credential"), credentialIid);
        else
            account.insert(QStringLiteral("password"), password);
        rows.append(account);
    }
    return rows;
}

void WizardPreparePage::reloadKeys()
{
    // При первом заполнении отмечен ключ шага «SSH-ключи»: им программа входит на хосты.
    if (!m_defaultKeyMarked && m_ctx) {
        QString privatePath = m_ctx->sshPrivateKeyPath;
        if (privatePath.isEmpty())
            privatePath = m_ctx->baseline.value(QStringLiteral("default_key_path")).toString();
        if (!privatePath.isEmpty()) {
            m_checkedKeys.insert(QFileInfo(privatePath).fileName());
            m_defaultKeyMarked = true;
        }
    }
    m_connection->get(QStringLiteral("/ssh/keys"), this, [this](const ApiResult &result) {
        if (!result.ok)
            return;
        const QString dir = result.object().value(QStringLiteral("ssh_dir")).toString();
        const QSignalBlocker blocker(m_keys);
        m_keys->clear();
        for (const QJsonValue &value : result.object().value(QStringLiteral("keys")).toArray()) {
            const QJsonObject key = value.toObject();
            if (!key.value(QStringLiteral("has_pub")).toBool())
                continue;
            const QString name = key.value(QStringLiteral("name")).toString();
            auto *item = new QListWidgetItem(QStringLiteral("%1 (%2)").arg(name, key.value(QStringLiteral("type")).toString()));
            item->setData(Qt::UserRole, name);
            item->setToolTip(QDir::toNativeSeparators(QDir(dir).filePath(name + QStringLiteral(".pub"))));
            item->setFlags(Qt::ItemIsUserCheckable | Qt::ItemIsEnabled);
            item->setCheckState(m_checkedKeys.contains(name) ? Qt::Checked : Qt::Unchecked);
            m_keys->addItem(item);
        }
    });
}

QStringList WizardPreparePage::checkedKeyNames() const
{
    QStringList names;
    for (int i = 0; i < m_keys->count(); ++i) {
        if (m_keys->item(i)->checkState() == Qt::Checked)
            names << m_keys->item(i)->data(Qt::UserRole).toString();
    }
    return names;
}

QStringList WizardPreparePage::checkedKeyUsers() const
{
    QStringList users;
    for (int i = 0; i < m_keyUsers->count(); ++i) {
        if (m_keyUsers->item(i)->checkState() == Qt::Checked)
            users << m_keyUsers->item(i)->data(Qt::UserRole).toString();
    }
    return users;
}

void WizardPreparePage::rebuildKeyUsers()
{
    // root, логины связок входа и «после», логины таблицы; без повторов, отметки по логину.
    QList<QPair<QString, QStringList>> roles{{QStringLiteral("root"), {}}};
    auto add = [&roles](const QString &login, const QString &role) {
        for (auto &[name, list] : roles) {
            if (name == login) {
                if (!role.isEmpty() && !list.contains(role))
                    list << role;
                return;
            }
        }
        roles.append({login, role.isEmpty() ? QStringList() : QStringList{role}});
    };
    if (m_ctx) {
        const QString connectLogin = credentialLogin(m_connect->currentIid());
        if (!connectLogin.isEmpty())
            add(connectLogin, QStringLiteral("вход при подготовке"));
        const QString afterLogin = credentialLogin(afterIid());
        if (!afterLogin.isEmpty())
            add(afterLogin, QStringLiteral("вход после подготовки"));
    }
    for (int row = 0; row < m_accounts->rowCount(); ++row) {
        QTableWidgetItem *item = m_accounts->item(row, 0);
        const QString login = item ? item->text().trimmed() : QString();
        if (!login.isEmpty())
            add(login, QStringLiteral("из таблицы"));
    }
    const QSignalBlocker blocker(m_keyUsers);
    m_keyUsers->clear();
    for (const auto &[login, list] : roles) {
        auto *item = new QListWidgetItem(list.isEmpty() ? login : QStringLiteral("%1 (%2)").arg(login, list.join(QStringLiteral(", "))));
        item->setData(Qt::UserRole, login);
        item->setFlags(Qt::ItemIsUserCheckable | Qt::ItemIsEnabled);
        item->setCheckState(m_keyUserMarks.value(login) ? Qt::Checked : Qt::Unchecked);
        m_keyUsers->addItem(item);
    }
}

void WizardPreparePage::updateAfterDefault()
{
    // Видна только с выбранными своими учётными данными «после»; если они и так по
    // умолчанию, галочка отмечена и неактивна.
    const QString iid = afterIid();
    m_credentialsForm->setRowVisible(m_afterDefault, !iid.isEmpty());
    const bool already = !iid.isEmpty() && m_ctx && iid == m_ctx->defaultCredentialIid;
    const QSignalBlocker blocker(m_afterDefault);
    m_afterDefault->setEnabled(!already);
    m_afterDefault->setChecked(already || m_afterDefaultWanted);
}

void WizardPreparePage::updateRevokeLabel()
{
    const QString login = connectLogin();
    m_revoke->setText(QStringLiteral("Отозвать права администратора у учётной записи подключения")
                      + (login.isEmpty() ? QStringLiteral(" (из данных для входа каждого хоста)") : QStringLiteral(" (%1)").arg(login)));
}

void WizardPreparePage::updateInheritLabels()
{
    const QString name = globalName();
    m_connect->setNoneLabel(QStringLiteral("(как у хоста, иначе по умолчанию: %1)").arg(name));
    m_afterDefaultLabel->setText(m_ctx && !m_ctx->defaultCredentialIid.isEmpty() ? QStringLiteral("по умолчанию: «%1»").arg(name)
                                                                             : QStringLiteral("по умолчанию не заданы"));
}

void WizardPreparePage::alignKeysMargin()
{
    // Правый край списков ключей - как у таблицы учётных записей.
    QWidget *box = m_accounts->parentWidget();
    if (!box || !box->isVisible())
        return;
    const int gap = box->width() - (m_accounts->geometry().right() + 1);
    QMargins margins = m_keysLayout->contentsMargins();
    if (gap >= 0 && margins.right() != gap) {
        margins.setRight(gap);
        m_keysLayout->setContentsMargins(margins);
    }
}

void WizardPreparePage::showEvent(QShowEvent *event)
{
    WizardPage::showEvent(event);
    QTimer::singleShot(0, this, &WizardPreparePage::alignKeysMargin);
}

void WizardPreparePage::resizeEvent(QResizeEvent *event)
{
    WizardPage::resizeEvent(event);
    alignKeysMargin();
}

void WizardPreparePage::onEnter(WizardContext &ctx)
{
    m_ctx = &ctx;
    m_connect->refresh();
    m_after->refresh();
    updateInheritLabels();
    updateRevokeLabel();
    updateAfterDefault();
    rebuildKeyUsers();
    reloadKeys();
}

void WizardPreparePage::collect(WizardContext &ctx)
{
    m_ctx = &ctx;
    const QString after = afterIid();
    const bool keys = m_keyCheck->isChecked();
    ctx.prepare = QJsonObject{
        {QStringLiteral("connect_credential_iid"), m_connect->currentIid()},
        {QStringLiteral("accounts"), accountRows()},
        {QStringLiteral("root_password"), m_rootCheck->isChecked() ? m_rootPassword->text() : QString()},
        {QStringLiteral("key_names"), QJsonArray::fromStringList(keys ? checkedKeyNames() : QStringList())},
        {QStringLiteral("key_users"), QJsonArray::fromStringList(keys ? checkedKeyUsers() : QStringList())},
        {QStringLiteral("permit_root"), m_permitCheck->isChecked() ? m_permitCombo->currentData().toString() : QString()},
        {QStringLiteral("after_credential_iid"), after},
        {QStringLiteral("revoke_admin"), m_revoke->isChecked()},
        // Уже учётные данные по умолчанию - менять нечего.
        {QStringLiteral("after_as_default"), !after.isEmpty() && after != ctx.defaultCredentialIid && m_afterDefault->isChecked()},
    };
}

QPair<bool, QString> WizardPreparePage::validate(WizardContext &ctx)
{
    if (!ctx.services.value(QStringLiteral("prepare")))
        return {true, QString()};
    if (m_rootCheck->isChecked()) {
        if (m_rootPassword->text().isEmpty())
            return {false, QStringLiteral("Введите новый пароль root или снимите галочку")};
        if (m_rootPassword->text() != m_rootConfirm->text())
            return {false, QStringLiteral("Пароль root и его повтор не совпадают")};
    }
    if (m_keyCheck->isChecked()) {
        if (ctx.prepare.value(QStringLiteral("key_names")).toArray().isEmpty())
            return {false, QStringLiteral("Отметьте ключи или снимите галочку «Добавить открытые ключи»")};
        if (ctx.prepare.value(QStringLiteral("key_users")).toArray().isEmpty())
            return {false, QStringLiteral("Отметьте учётные записи для ключей или снимите галочку «Добавить открытые ключи»")};
    }
    // Остальные проверки и предупреждения - в ядре (те же правила, что у установщика).
    const ApiResult result = syncRequest(m_connection, "POST", QStringLiteral("/setup/prepare/check"),
                                         QJsonObject{{QStringLiteral("prepare"), ctx.prepare},
                                                     {QStringLiteral("credentials"), wizardCredentialsBody(m_draft, ctx.defaultCredentialIid)},
                                                     {QStringLiteral("hosts"), ctx.hosts}},
                                         this);
    if (!result.ok)
        return {false, result.message};
    const QJsonObject reply = result.object();
    if (!reply.value(QStringLiteral("ok")).toBool())
        return {false, reply.value(QStringLiteral("error")).toString()};
    QStringList warnings;
    for (const QJsonValue &value : reply.value(QStringLiteral("warnings")).toArray())
        warnings << value.toString();
    return {true, warnings.join(QStringLiteral("\n\n"))};
}

QString WizardPreparePage::summaryHtml(const WizardContext &ctx) const
{
    const QJsonObject &plan = ctx.prepare;
    auto name = [this](const QString &iid) {
        const QJsonObject credential = credentialById(iid);
        if (credential.isEmpty())
            return QStringLiteral("-");
        return CoreData::credentialLabel(credential);
    };
    const QString global = globalName();
    QStringList accounts;
    for (const QJsonValue &value : plan.value(QStringLiteral("accounts")).toArray()) {
        const QJsonObject account = value.toObject();
        QString text = account.value(QStringLiteral("login")).toString().toHtmlEscaped();
        if (account.value(QStringLiteral("nopasswd")).toBool())
            text += QStringLiteral(" (sudo без пароля)");
        else if (account.value(QStringLiteral("admin")).toBool())
            text += QStringLiteral(" (sudo)");
        accounts << text;
    }
    QString permit = QStringLiteral("не меняется");
    for (const auto &[value, label] : permitChoices()) {
        if (value == plan.value(QStringLiteral("permit_root")).toString())
            permit = label;
    }
    const QString connectIid = plan.value(QStringLiteral("connect_credential_iid")).toString();
    const QString afterIidValue = plan.value(QStringLiteral("after_credential_iid")).toString();
    const QString connectName = connectIid.isEmpty() ? QStringLiteral("как у хоста, иначе по умолчанию: ") + global : name(connectIid);
    const QString afterName = afterIidValue.isEmpty() ? QStringLiteral("по умолчанию: ") + global : name(afterIidValue);
    const QString who = connectLogin().isEmpty() ? QStringLiteral("учётной записи входа") : connectLogin();
    const QJsonArray keys = plan.value(QStringLiteral("key_names")).toArray();
    QStringList users;
    for (const QJsonValue &value : plan.value(QStringLiteral("key_users")).toArray())
        users << value.toString();
    const bool asDefault = plan.value(QStringLiteral("after_as_default")).toBool();
    QString text = QStringLiteral("данные для входа при подготовке: «%1»; учётные записи: %2; пароль root: %3; ")
                       .arg(connectName.toHtmlEscaped(), accounts.isEmpty() ? QStringLiteral("нет") : accounts.join(QStringLiteral(", ")),
                            plan.value(QStringLiteral("root_password")).toString().isEmpty() ? QStringLiteral("не меняется")
                                                                                             : QStringLiteral("меняется"));
    text += keys.isEmpty() ? QStringLiteral("ключи не добавляются; ")
                           : QStringLiteral("ключи: %1 для %2; ").arg(keys.size()).arg(users.join(QStringLiteral(", ")).toHtmlEscaped());
    text += QStringLiteral("вход root по SSH: %1; ").arg(permit);
    if (plan.value(QStringLiteral("revoke_admin")).toBool())
        text += QStringLiteral("права администратора у «%1» отзываются; ").arg(who.toHtmlEscaped());
    text += QStringLiteral("данные для входа после подготовки: «%1»").arg(afterName.toHtmlEscaped());
    if (asDefault)
        text += QStringLiteral(", при «Готово» станут данными для входа по умолчанию");
    const int prepared = int(ctx.credentialAssignments.size());
    if (prepared && asDefault)
        text += QStringLiteral(". Записи %1 хост(ов) при сохранении будут наследовать учётные данные по умолчанию (свои учётные "
                               "данные хоста снимаются)")
                    .arg(prepared);
    else if (prepared)
        text += QStringLiteral(". Записям %1 хост(ов) при сохранении будут назначены учётные данные после подготовки (свои "
                               "учётные данные хоста заменяются)")
                    .arg(prepared);
    return text;
}

// --- Пакеты ------------------------------------------------------------------------------------

WizardPackagesPage::WizardPackagesPage(QWidget *parent) : WizardPage(parent)
{
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(12, 12, 12, 12);
    layout->setSpacing(8);
    layout->addWidget(wizardHint(QStringLiteral(
        "Выберите пакеты для установки на хосты. Можно добавить свои пакеты в текстовом поле ниже (по одному на строку "
        "или через пробел/запятую).")));
    auto *builtin = new QLabel(QStringLiteral("Будут установлены следующие пакеты:"));
    builtin->setStyleSheet(QStringLiteral("font-weight: bold;"));
    layout->addWidget(builtin);
    m_listLayout = new QVBoxLayout;
    m_listLayout->setContentsMargins(0, 0, 0, 0);
    m_listLayout->setSpacing(layout->spacing());
    layout->addLayout(m_listLayout);
    auto *custom = new QLabel(QStringLiteral("Дополнительные пакеты (ручной ввод):"));
    custom->setStyleSheet(QStringLiteral("font-weight: bold;"));
    layout->addWidget(custom);
    m_custom = new QPlainTextEdit;
    m_custom->setPlaceholderText(QStringLiteral("Например: qt5-qttools\nили: qt5-qttools polkit qdbus-qt5"));
    m_custom->setMaximumHeight(80);
    layout->addWidget(m_custom);
    layout->addStretch();
    setPackages({});
}

void WizardPackagesPage::setPackages(const QJsonObject &info)
{
    while (QLayoutItem *item = m_listLayout->takeAt(0)) {
        delete item->widget();
        delete item;
    }
    m_checks.clear();
    m_order.clear();
    m_dependencies.clear();
    const QJsonObject dependencies = info.value(QStringLiteral("dependencies")).toObject();
    for (const QJsonValue &value : info.value(QStringLiteral("extra")).toArray()) {
        const QString package = value.toString();
        auto *check = new QCheckBox(package);
        check->setChecked(true);
        m_listLayout->addWidget(check);
        m_checks.insert(package, check);
        m_order << package;
        QStringList deps;
        for (const QJsonValue &dep : dependencies.value(package).toArray())
            deps << dep.toString();
        m_dependencies.insert(package, deps);
        if (!deps.isEmpty()) {
            auto *label = new QLabel(QStringLiteral("Будут установлены: %1").arg(deps.join(QStringLiteral(", "))));
            label->setStyleSheet(QStringLiteral("color: gray; padding-left: 20px;"));
            m_listLayout->addWidget(label);
        }
    }
    if (m_order.isEmpty()) {
        auto *empty = new QLabel(QStringLiteral("(нет встроенных пакетов)"));
        empty->setStyleSheet(QStringLiteral("color: gray; padding-left: 20px;"));
        m_listLayout->addWidget(empty);
    }
}

QStringList WizardPackagesPage::selectedPackages() const
{
    // Отмеченные встроенные пакеты с зависимостями, затем ручной ввод; без повторов.
    QStringList packages;
    for (const QString &package : m_order) {
        if (!m_checks.value(package)->isChecked() || packages.contains(package))
            continue;
        packages << package;
        for (const QString &dep : m_dependencies.value(package)) {
            if (!packages.contains(dep))
                packages << dep;
        }
    }
    static const QRegularExpression separators(QStringLiteral("[\\s,]+"));
    for (const QString &part : m_custom->toPlainText().trimmed().split(separators, Qt::SkipEmptyParts)) {
        if (!packages.contains(part))
            packages << part;
    }
    return packages;
}

void WizardPackagesPage::collect(WizardContext &ctx)
{
    ctx.packages = selectedPackages();
}

QPair<bool, QString> WizardPackagesPage::validate(WizardContext &ctx)
{
    static const QRegularExpression name(QStringLiteral("^[A-Za-z0-9][A-Za-z0-9+_.:\\-]*$"));
    for (const QString &package : std::as_const(ctx.packages)) {
        if (!name.match(package).hasMatch())
            return {false, QStringLiteral("Имена пакетов содержат недопустимые символы.")};
    }
    return {true, QString()};
}

QString WizardPackagesPage::summaryHtml(const WizardContext &ctx) const
{
    return QStringLiteral("<b>Пакеты:</b> %1").arg(ctx.packages.size());
}

// --- Установка ---------------------------------------------------------------------------------

WizardInstallPage::WizardInstallPage(CoreConnection *connection, CoreData *draft, QWidget *parent)
    : WizardPage(parent), m_connection(connection), m_draft(draft)
{
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(12, 12, 12, 12);
    layout->setSpacing(8);
    layout->addWidget(wizardHint(QStringLiteral(
        "Отметьте хосты в дереве для установки. Ключи (SSH и Veyon) готовятся на локальных шагах и только деплоятся на "
        "хосты. Статус каждого сервиса - в его колонке дерева по мере выполнения; подробности выбранной ячейки - под "
        "деревом, двойной клик по хосту - полный журнал хоста.\n"
        "Вход - с данными для входа хоста (шаг «Хосты»). Вход не под root идёт через sudo с паролем из них, кроме хостов "
        "со значением «Нет» в колонке «Sudo» (подготовка не под root идёт через sudo всегда).")));
    auto *servicesRow = new QHBoxLayout;
    auto *servicesTitle = new QLabel(QStringLiteral("Сервисы:"));
    servicesTitle->setStyleSheet(QStringLiteral("font-weight: bold;"));
    servicesRow->addWidget(servicesTitle);
    m_servicesLabel = new QLabel;
    m_servicesLabel->setStyleSheet(QStringLiteral("color: gray;"));
    servicesRow->addWidget(m_servicesLabel);
    servicesRow->addStretch();
    layout->addLayout(servicesRow);

    // Дерево хостов с колонками сервисов: отметка, ход и итог установки в одном виде.
    auto *tableWrap = new QWidget;
    auto *tableLayout = new QVBoxLayout(tableWrap);
    tableLayout->setContentsMargins(0, 0, 0, 0);
    tableLayout->setSpacing(4);
    m_tree = new DeviceTreeView;
    m_tree->setReadOnly(true);
    m_tree->setHeaderHidden(false);
    tableLayout->addWidget(m_tree, 1);
    connect(m_tree->treeModel(), &QStandardItemModel::itemChanged, this, [this](QStandardItem *item) {
        // Отметка хоста или папки меняет состав установки, пока она не идёт.
        if (m_syncing || m_active || m_preparing || item->column() != 0)
            return;
        // Пачка изменений (загрузка дерева, отметка папки каскадом) - одно перестроение.
        if (m_rebuildQueued)
            return;
        m_rebuildQueued = true;
        QTimer::singleShot(0, this, [this] {
            m_rebuildQueued = false;
            if (!m_active && !m_preparing)
                rebuildTable();
        });
    });
    connect(m_tree->selectionModel(), &QItemSelectionModel::currentChanged, this, [this](const QModelIndex &current) {
        const int row = int(m_rowIids.indexOf(current.siblingAtColumn(0).data(DeviceTreeView::IidRole).toString()));
        if (row >= 0)
            m_table->setCurrentCell(row, qMax(0, current.column()));
    });
    connect(m_tree, &QTreeView::doubleClicked, this, [this](const QModelIndex &index) {
        const int row = int(m_rowIids.indexOf(index.siblingAtColumn(0).data(DeviceTreeView::IidRole).toString()));
        if (row >= 0)
            showHostLog(row);
    });
    // Таблица - хранилище состояния ячеек и отчёта; на экране её заменяют колонки дерева.
    m_table = new QTableWidget(0, 1, this);
    m_table->hide();
    m_table->setHorizontalHeaderLabels({QStringLiteral("Хост")});
    m_table->verticalHeader()->setVisible(false);
    m_table->setIconSize(QSize(20, 20));
    m_table->verticalHeader()->setDefaultSectionSize(26);
    m_table->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_table->setSelectionMode(QAbstractItemView::SingleSelection);
    m_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    connect(m_table, &QTableWidget::currentCellChanged, this, [this](int row, int column) { onCurrentCellChanged(row, column); });
    auto *buttons = new QHBoxLayout;
    m_report = new QPushButton(QStringLiteral("Отчёт"));
    auto *menu = new QMenu(m_report);
    m_copyHost = menu->addAction(QStringLiteral("Копировать выбранный хост"), this, [this] {
        const QString iid = selectedIid();
        if (!iid.isEmpty())
            QApplication::clipboard()->setText(reportText({iid}));
    });
    menu->addAction(QStringLiteral("Копировать всё"), this, [this] { QApplication::clipboard()->setText(reportText(m_rowIids)); });
    menu->addAction(QStringLiteral("Сохранить всё…"), this, [this] {
        const QString path = QFileDialog::getSaveFileName(this, QStringLiteral("Сохранить отчёт"), QStringLiteral("dno-tool-setup.txt"),
                                                          QStringLiteral("Текст (*.txt)"));
        if (path.isEmpty())
            return;
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate) || file.write(reportText(m_rowIids).toUtf8()) < 0)
            QMessageBox::warning(this, QStringLiteral("Отчёт"), QStringLiteral("Не удалось сохранить отчёт:\n%1").arg(file.errorString()));
    });
    connect(menu, &QMenu::aboutToShow, this, [this] { m_copyHost->setEnabled(!selectedIid().isEmpty()); });
    m_report->setMenu(menu);
    buttons->addWidget(m_report);
    buttons->addStretch();
    m_install = new QPushButton(QStringLiteral("Установить"));
    m_install->setIcon(icons::icon(QStringLiteral("result_executing")));
    m_install->setIconSize(QSize(18, 18));
    connect(m_install, &QPushButton::clicked, this, &WizardInstallPage::startInstall);
    buttons->addWidget(m_install);
    m_abort = new QPushButton(QStringLiteral("Прервать"));
    connect(m_abort, &QPushButton::clicked, this, &WizardInstallPage::abortInstall);
    m_abort->setVisible(false);
    buttons->addWidget(m_abort);
    tableLayout->addLayout(buttons);

    // Как в диагностике: подробности выбранного хоста и общий журнал.
    m_details = new ReportView;
    m_details->setOpenLinks(false);
    connect(m_details, &QTextBrowser::anchorClicked, this, &WizardInstallPage::onDetailsLink);
    m_details->setPlaceholderText(QStringLiteral("Выберите хост или ячейку сервиса в дереве: здесь появятся результаты, сначала проблемы."));
    m_log = new QPlainTextEdit;
    m_log->setReadOnly(true);
    m_log->setMaximumBlockCount(2000);
    m_log->setStyleSheet(QStringLiteral("font-family: monospace;"));
    m_tabs = new QTabWidget;
    m_tabs->setDocumentMode(true);
    m_tabs->addTab(m_details, QStringLiteral("Подробности"));
    m_tabs->addTab(m_log, QStringLiteral("Журнал"));
    connect(m_tabs, &QTabWidget::currentChanged, this, [this](int index) {
        if (index == 1)
            m_tabs->setTabIcon(1, QIcon());
    });
    auto *vertical = new QSplitter(Qt::Vertical);
    vertical->addWidget(tableWrap);
    vertical->addWidget(m_tabs);
    vertical->setStretchFactor(0, 3);
    vertical->setStretchFactor(1, 2);
    layout->addWidget(vertical, 1);
}

QString WizardInstallPage::signature() const
{
    if (!m_ctx)
        return {};
    QJsonObject services;
    for (auto it = m_ctx->services.cbegin(); it != m_ctx->services.cend(); ++it)
        services.insert(it.key(), it.value());
    const QJsonObject data{{QStringLiteral("hosts"), m_ctx->hosts},
                           {QStringLiteral("services"), services},
                           {QStringLiteral("vnc"), protocol::setupVnc(m_ctx->vncServer, m_ctx->vncPort,
                                                                      m_ctx->vncPassword, m_ctx->vncPasswordLogin)},
                           {QStringLiteral("ssh"), QJsonArray{m_ctx->sshPrivateKeyPath, m_ctx->sshPublicKey}},
                           {QStringLiteral("veyon"), QJsonArray{m_ctx->veyonKeyName, m_ctx->veyonSettings}},
                           {QStringLiteral("packages"), QJsonArray::fromStringList(m_ctx->packages)},
                           {QStringLiteral("credentials"), wizardCredentialsBody(m_draft, m_ctx->defaultCredentialIid)},
                           {QStringLiteral("prepare"), m_ctx->prepare}};
    return QString::fromLatin1(
        QCryptographicHash::hash(QJsonDocument(data).toJson(QJsonDocument::Compact), QCryptographicHash::Sha256).toHex());
}

void WizardInstallPage::onEnter(WizardContext &ctx)
{
    m_ctx = &ctx;
    if (m_active || m_preparing)
        return;
    m_tree->loadSnapshot(ctx.hosts);
    QStringList names;
    for (const auto &[key, label] : remoteServices()) {
        if (ctx.services.value(key))
            names << label;
    }
    m_servicesLabel->setText(names.isEmpty() ? QStringLiteral("Сервисы не выбраны")
                                             : QStringLiteral("Будут установлены: ") + names.join(QStringLiteral(", ")));
    if (signature() != m_tableSignature)
        rebuildTable();
    else
        syncTree();
}

void WizardInstallPage::collect(WizardContext &ctx)
{
    m_ctx = &ctx;
    ctx.installRan = m_ran;
}

QString WizardInstallPage::summaryHtml(const WizardContext &) const
{
    if (!m_ran)
        return QStringLiteral("Установка: не выполнялась");
    // Счёт ячеек по итогам в порядке первого появления.
    QStringList order;
    QHash<QString, int> counts;
    for (const QString &iid : m_rowIids) {
        for (const QString &service : m_services) {
            const int code = m_codes.value(iid).value(service, -1);
            const QString text = code >= 0 ? installreport::statusText(code) : QStringLiteral("ожидание");
            if (!counts.contains(text))
                order << text;
            counts[text] += 1;
        }
    }
    QStringList parts;
    for (const QString &text : order)
        parts << QStringLiteral("%1: %2").arg(text).arg(counts.value(text));
    return QStringLiteral("Установка: ") + parts.join(QStringLiteral(", "));
}

void WizardInstallPage::rebuildTable()
{
    m_tableSignature = signature();
    m_services.clear();
    for (const auto &[key, label] : remoteServices()) {
        if (m_ctx && m_ctx->services.value(key))
            m_services << key;
    }
    QStringList headers{QStringLiteral("Хост")};
    for (const QString &service : std::as_const(m_services))
        headers << (service == QLatin1String("vnc") ? QStringLiteral("VNC (%1)").arg(m_ctx->vncServer) : serviceLabel(service));
    m_table->setColumnCount(int(headers.size()));
    m_table->setHorizontalHeaderLabels(headers);
    m_table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    for (int column = 1; column < headers.size(); ++column)
        m_table->horizontalHeader()->setSectionResizeMode(column, QHeaderView::ResizeToContents);
    m_table->setRowCount(0);
    m_rowIids.clear();
    m_names.clear();
    m_hosts.clear();
    m_codes.clear();
    m_outputs.clear();
    m_info.clear();
    m_expanded.clear();
    m_showSuccesses = false;
    const QList<CheckedHost> checked = m_tree->checkedHosts();
    for (int row = 0; row < checked.size(); ++row) {
        const QJsonObject host = checked.at(row).host;
        const QString address = host.value(QStringLiteral("host")).toString();
        QString name = host.value(QStringLiteral("name")).toString();
        if (name.isEmpty())
            name = address;
        m_table->insertRow(row);
        auto *hostItem = new QTableWidgetItem(name);
        hostItem->setToolTip(address);
        hostItem->setIcon(icons::icon(QStringLiteral("result_pending")));
        m_table->setItem(row, 0, hostItem);
        const QString iid = checked.at(row).iid;
        m_rowIids << iid;
        m_names.insert(iid, name);
        m_hosts.insert(iid, address);
        for (int column = 1; column < headers.size(); ++column) {
            auto *item = new QTableWidgetItem;
            item->setIcon(icons::icon(QStringLiteral("result_pending")));
            item->setToolTip(QStringLiteral("Ожидание"));
            item->setTextAlignment(Qt::AlignCenter);
            m_table->setItem(row, column, item);
        }
    }
    syncTree();
    showDetails();
}

void WizardInstallPage::syncTree()
{
    // Колонки сервисов дерева повторяют ячейки таблицы состояния (значок и подсказка).
    m_syncing = true;
    // Без перерисовки и пересчёта ширины колонок на каждую ячейку: на тысячах хостов это минуты.
    m_tree->setUpdatesEnabled(false);
    QHeaderView *header = m_tree->header();
    header->setStretchLastSection(false);
    for (int column = 0; column < header->count(); ++column)
        header->setSectionResizeMode(column, QHeaderView::Fixed);
    QStandardItemModel *model = m_tree->treeModel();
    const int columns = m_table->columnCount();
    model->setColumnCount(columns);
    model->setHorizontalHeaderItem(0, new QStandardItem(QStringLiteral("Хост")));
    for (int column = 1; column < columns; ++column) {
        QTableWidgetItem *headerSource = m_table->horizontalHeaderItem(column);
        model->setHorizontalHeaderItem(column, new QStandardItem(headerSource ? headerSource->text() : QString()));
    }
    std::function<void(QStandardItem *)> walk = [&](QStandardItem *parent) {
        for (int r = 0; r < parent->rowCount(); ++r) {
            QStandardItem *child = parent->child(r, 0);
            if (!child)
                continue;
            const QString iid = child->data(DeviceTreeView::IidRole).toString();
            const int row = iid.isEmpty() ? -1 : int(m_rowIids.indexOf(iid));
            for (int column = 1; column < columns; ++column) {
                QStandardItem *cell = parent->child(r, column);
                const bool created = !cell;
                if (created) {
                    cell = new QStandardItem;
                    cell->setEditable(false);
                    cell->setTextAlignment(Qt::AlignCenter);
                }
                QTableWidgetItem *source = row >= 0 ? m_table->item(row, column) : nullptr;
                cell->setIcon(source ? source->icon() : QIcon());
                cell->setToolTip(source ? source->toolTip() : QString());
                if (created)
                    parent->setChild(r, column, cell);
            }
            walk(child);
        }
    };
    walk(model->invisibleRootItem());
    header->setSectionResizeMode(0, QHeaderView::Stretch);
    for (int column = 1; column < columns; ++column)
        header->setSectionResizeMode(column, QHeaderView::ResizeToContents);
    m_tree->setUpdatesEnabled(true);
    m_syncing = false;
}

void WizardInstallPage::syncTreeCell(const QString &iid, int column)
{
    const int row = int(m_rowIids.indexOf(iid));
    QStandardItem *host = m_tree->hostItem(iid);
    QTableWidgetItem *source = row >= 0 ? m_table->item(row, column) : nullptr;
    if (!host || !source)
        return;
    QStandardItem *parent = host->parent() ? host->parent() : m_tree->treeModel()->invisibleRootItem();
    QStandardItem *cell = parent->child(host->row(), column);
    if (!cell)
        return;
    m_syncing = true;
    cell->setIcon(source->icon());
    cell->setToolTip(source->toolTip());
    m_syncing = false;
}

void WizardInstallPage::setActive(bool active)
{
    m_active = active;
    m_install->setVisible(!active);
    m_abort->setVisible(active);
    emit installStateChanged(active);
}

void WizardInstallPage::startInstall()
{
    if (m_active || m_preparing || !m_ctx)
        return;
    WizardContext &ctx = *m_ctx;
    const QList<CheckedHost> checked = m_tree->checkedHosts();
    if (checked.isEmpty()) {
        QMessageBox::information(this, QStringLiteral("Установка"), QStringLiteral("Отметьте хосты для установки (поставьте галочки в дереве)."));
        return;
    }
    QJsonObject services;
    bool any = false;
    for (const auto &[key, label] : remoteServices()) {
        const bool enabled = ctx.services.value(key);
        services.insert(key, enabled);
        any = any || enabled;
    }
    if (!any) {
        QMessageBox::information(this, QStringLiteral("Установка"), QStringLiteral("Не выбран ни один сервис."));
        return;
    }
    if (m_collect && !m_collect())
        return;
    if (ctx.services.value(QStringLiteral("ssh")) && (ctx.sshPublicKey.isEmpty() || ctx.sshPrivateKeyPath.isEmpty())) {
        QMessageBox::critical(this, QStringLiteral("SSH"),
                              QStringLiteral("Закрытый SSH-ключ отсутствует или пара ключей недоступна. Проверьте шаг SSH."));
        return;
    }
    QStringList local;
    if (ctx.services.value(QStringLiteral("vnc")) && ctx.vncServer == QLatin1String("krfb")) {
        const ApiResult packages = syncRequest(m_connection, "GET", QStringLiteral("/setup/local-packages"), {}, this);
        for (const QJsonValue &value : packages.object().value(QStringLiteral("packages")).toArray())
            local << value.toString();
        if (!local.isEmpty()
            && QMessageBox::question(this, QStringLiteral("Локальные пакеты"),
                                     QStringLiteral("Установить на этой машине: %1?").arg(local.join(QStringLiteral(", "))),
                                     QMessageBox::Yes | QMessageBox::No, QMessageBox::No)
                   != QMessageBox::Yes)
            local.clear();
    }
    QJsonArray hosts;
    for (const CheckedHost &entry : checked) {
        const QJsonObject host = entry.host;
        QJsonObject item{{QStringLiteral("iid"), entry.iid},
                         {QStringLiteral("name"), host.value(QStringLiteral("name"))},
                         {QStringLiteral("host"), host.value(QStringLiteral("host"))}};
        for (const QString &key : {QStringLiteral("port"), QStringLiteral("vnc_port"), QStringLiteral("credential_iid"),
                                   QStringLiteral("use_sudo")}) {
            if (host.contains(key) && !host.value(key).isNull())
                item.insert(key, host.value(key));
        }
        hosts.append(item);
    }
    QJsonObject body{{QStringLiteral("hosts"), hosts},
                     {QStringLiteral("services"), services},
                     {QStringLiteral("credentials"), wizardCredentialsBody(m_draft, ctx.defaultCredentialIid)},
                     {QStringLiteral("ssh_public_key"), ctx.sshPublicKey},
                     {QStringLiteral("ssh_private_key_path"), ctx.sshPrivateKeyPath},
                     {QStringLiteral("veyon_key_name"), ctx.veyonKeyName},
                     {QStringLiteral("veyon_server_port"), ctx.veyonSettings.value(QStringLiteral("server_port")).toInt(11100)},
                     {QStringLiteral("extra_packages"), QJsonArray::fromStringList(ctx.packages)},
                     {QStringLiteral("local_packages"), QJsonArray::fromStringList(local)}};
    const auto vnc = protocol::setupVnc(ctx.vncServer, ctx.vncPort, ctx.vncPassword, ctx.vncPasswordLogin);
    for (auto it = vnc.begin(); it != vnc.end(); ++it)
        body.insert(it.key(), it.value());
    if (ctx.services.value(QStringLiteral("prepare")))
        body.insert(QStringLiteral("prepare"), ctx.prepare);
    m_afterCredential = ctx.prepare.value(QStringLiteral("after_credential_iid")).toString();
    ctx.installPrepare = ctx.services.value(QStringLiteral("prepare")) ? ctx.prepare : QJsonObject();
    m_abortRequested = false;
    rebuildTable();
    m_log->clear();
    m_ran = true;
    ctx.installRan = true;
    sendInstall(body);
}

void WizardInstallPage::sendInstall(const QJsonObject &body)
{
    m_preparing = true;
    m_installId.clear();
    setActive(true);
    const int count = int(body.value(QStringLiteral("hosts")).toArray().size());
    m_connection->request("POST", QStringLiteral("/setup/install"), body, {}, this, [this, count](const ApiResult &result) {
        m_preparing = false;
        if (!result.ok) {
            m_log->appendPlainText(result.message);
            finalizePending(ResultError, result.message);
            setActive(false);
            return;
        }
        // События могли прийти раньше ответа: тогда идентификатор уже известен.
        const QString id = result.object().value(QStringLiteral("install_id")).toString();
        if (m_installId.isEmpty())
            m_installId = id;
        if (m_active)
            m_log->appendPlainText(QStringLiteral("=== Запуск установки на %1 хост(ов) ===").arg(count));
        if (m_abortRequested && m_active)
            m_connection->request("POST", QStringLiteral("/setup/install/%1/cancel").arg(m_installId), QJsonObject(), {}, this,
                                  [](const ApiResult &) {});
    });
}

void WizardInstallPage::abortInstall()
{
    if (!m_active)
        return;
    m_abortRequested = true;
    m_log->appendPlainText(QStringLiteral("=== Прерывание установки... ==="));
    if (!m_installId.isEmpty())
        m_connection->request("POST", QStringLiteral("/setup/install/%1/cancel").arg(m_installId), QJsonObject(), {}, this,
                              [](const ApiResult &) {});
}

void WizardInstallPage::handleEvent(const QString &type, const QJsonObject &data)
{
    if (!type.startsWith(QLatin1String("setup.install.")) || !m_active
        || data.value(QStringLiteral("client_id")).toString() != m_connection->clientId())
        return;
    const QString id = data.value(QStringLiteral("install_id")).toString();
    if (m_installId.isEmpty() && m_preparing)
        m_installId = id;
    if (id != m_installId)
        return;
    if (type == QLatin1String("setup.install.status")) {
        m_log->appendPlainText(data.value(QStringLiteral("message")).toString());
    } else if (type == QLatin1String("setup.install.result")) {
        onServiceResult(data.value(QStringLiteral("iid")).toString(), data.value(QStringLiteral("service")).toString(),
                        data.value(QStringLiteral("code")).toInt(ResultError), data.value(QStringLiteral("output")).toString());
    } else if (type == QLatin1String("setup.install.log")) {
        onHostLog(data.value(QStringLiteral("host")).toString(), data.value(QStringLiteral("service")).toString(),
                  data.value(QStringLiteral("message")).toString());
    } else if (type == QLatin1String("setup.install.error")) {
        m_log->appendPlainText(QStringLiteral("ОШИБКА: ") + data.value(QStringLiteral("message")).toString());
        if (m_tabs->currentIndex() != 1)
            m_tabs->setTabIcon(1, icons::icon(QStringLiteral("result_failure")));
    } else if (type == QLatin1String("setup.install.finished")) {
        onFinished(data.value(QStringLiteral("aborted")).toBool());
    }
}

void WizardInstallPage::connectionRestored()
{
    if (!m_active)
        return;
    m_log->appendPlainText(QStringLiteral("=== Связь с ядром прервалась: установка остановлена ==="));
    m_abortRequested = true;
    m_preparing = false;
    onFinished(true);
}

void WizardInstallPage::onServiceResult(const QString &iid, const QString &service, int code, const QString &output)
{
    const int row = int(m_rowIids.indexOf(iid));
    const int column = int(m_services.indexOf(service)) + 1;
    if (row < 0 || column < 1)
        return;
    QTableWidgetItem *item = m_table->item(row, column);
    if (!item) {
        item = new QTableWidgetItem;
        m_table->setItem(row, column, item);
    }
    const QString icon = installreport::statusIcon(code);
    if (!icon.isEmpty())
        item->setIcon(icons::icon(icon));
    const QString text = installreport::statusText(code);
    const QString shortText = installreport::shortLine(output, code);
    item->setToolTip(shortText.isEmpty() ? text : text + QLatin1Char('\n') + shortText);
    item->setTextAlignment(Qt::AlignCenter);
    syncTreeCell(iid, column);
    m_outputs[iid].insert(service, output);
    m_codes[iid].insert(service, code);
    updateHostItem(iid);
    if (iid == selectedIid())
        showDetails();
    // Подготовленный хост получит учётные данные «после» при сохранении мастера.
    if (service == QLatin1String("prepare") && m_ctx && (code == ResultSuccess || code == ResultIgnore))
        m_ctx->credentialAssignments.insert(iid, m_afterCredential);
}

void WizardInstallPage::onHostLog(const QString &host, const QString &service, const QString &message)
{
    m_log->appendPlainText(QStringLiteral("[%1] %2: %3").arg(host, serviceLabel(service), message));
    if (service == QLatin1String("ssh")) {
        for (const QString &iid : std::as_const(m_rowIids)) {
            if (m_hosts.value(iid) == host) {
                m_info[iid].append(message);
                break;
            }
        }
    }
}

void WizardInstallPage::finalizePending(int code, const QString &message)
{
    for (const QString &iid : std::as_const(m_rowIids)) {
        for (const QString &service : std::as_const(m_services)) {
            if (!m_codes.value(iid).contains(service))
                onServiceResult(iid, service, code, message);
        }
    }
}

void WizardInstallPage::onFinished(bool aborted)
{
    const bool cancelled = aborted || m_abortRequested;
    finalizePending(cancelled ? ResultAbort : ResultError, cancelled ? QStringLiteral("Прервано") : QStringLiteral("Операция не вернула результат"));
    m_installId.clear();
    setActive(false);
    m_log->appendPlainText(cancelled ? QStringLiteral("=== Установка отменена ===")
                                     : QStringLiteral("=== %1 ===").arg(summaryHtml(m_ctx ? *m_ctx : WizardContext())));
}

QString WizardInstallPage::selectedIid() const
{
    return m_rowIids.value(m_table->currentRow());
}

QList<QPair<QString, QString>> WizardInstallPage::reportServices() const
{
    QList<QPair<QString, QString>> services;
    for (int index = 0; index < m_services.size(); ++index) {
        QTableWidgetItem *header = m_table->horizontalHeaderItem(index + 1);
        services.append({m_services.at(index), header ? header->text() : serviceLabel(m_services.at(index))});
    }
    return services;
}

installreport::HostEntry WizardInstallPage::hostEntry(const QString &iid) const
{
    return {m_names.value(iid, iid), m_hosts.value(iid), m_codes.value(iid), m_outputs.value(iid), m_info.value(iid)};
}

void WizardInstallPage::updateHostItem(const QString &iid)
{
    const int row = int(m_rowIids.indexOf(iid));
    QTableWidgetItem *item = row >= 0 ? m_table->item(row, 0) : nullptr;
    if (!item)
        return;
    QList<int> codes;
    for (const QString &service : std::as_const(m_services))
        codes << m_codes.value(iid).value(service, -1);
    const auto [status, icon] = installreport::hostStatus(codes);
    item->setIcon(icons::icon(icon));
    item->setToolTip(QStringLiteral("%1\nИтог: %2").arg(m_hosts.value(iid), status));
}

void WizardInstallPage::showDetails()
{
    const QString iid = selectedIid();
    QString text;
    if (!iid.isEmpty()) {
        QSet<QString> expanded;
        for (const auto &pair : std::as_const(m_expanded)) {
            if (pair.first == iid)
                expanded.insert(pair.second);
        }
        text = installreport::detailsHtml(hostEntry(iid), reportServices(), expanded, m_showSuccesses);
    }
    if (text == m_detailsHtml)
        return;
    m_detailsHtml = text;
    QScrollBar *bar = m_details->verticalScrollBar();
    const int position = bar->value();
    m_details->setHtml(text);
    bar->setValue(position);
}

void WizardInstallPage::onCurrentCellChanged(int row, int column)
{
    // Щелчок по ячейке сервиса раскрывает его запись в подробностях.
    const QString iid = m_rowIids.value(row);
    const QString service = column >= 1 ? m_services.value(column - 1) : QString();
    const bool hasCode = !iid.isEmpty() && !service.isEmpty() && m_codes.value(iid).contains(service);
    if (hasCode) {
        m_expanded.insert({iid, service});
        const int code = m_codes.value(iid).value(service);
        if (code == ResultSuccess || code == ResultIgnore)
            m_showSuccesses = true;
    }
    showDetails();
    if (hasCode) {
        m_tabs->setCurrentIndex(0);
        m_details->scrollToAnchor(service);
    }
}

void WizardInstallPage::onDetailsLink(const QUrl &url)
{
    const QString iid = selectedIid();
    const QString target = url.toString();
    if (iid.isEmpty())
        return;
    if (target == QLatin1String("toggle:successes")) {
        m_showSuccesses = !m_showSuccesses;
    } else if (target.startsWith(QLatin1String("toggle:"))) {
        const QPair<QString, QString> key{iid, target.section(QLatin1Char(':'), 1)};
        if (m_expanded.contains(key))
            m_expanded.remove(key);
        else
            m_expanded.insert(key);
    } else if (target == QLatin1String("log:open")) {
        showHostLog(int(m_rowIids.indexOf(iid)));
        return;
    }
    showDetails();
}

QString WizardInstallPage::reportText(const QStringList &iids) const
{
    QList<installreport::HostEntry> hosts;
    for (const QString &iid : iids)
        hosts << hostEntry(iid);
    return QStringLiteral("Установка сервисов мастера настройки, %1\n").arg(QDateTime::currentDateTime().toString(QStringLiteral("dd.MM.yyyy HH:mm:ss")))
           + installreport::textReport(hosts, reportServices());
}

void WizardInstallPage::showHostLog(int row)
{
    const QString iid = m_rowIids.value(row);
    if (iid.isEmpty() || (m_outputs.value(iid).isEmpty() && m_info.value(iid).isEmpty()))
        return;
    QDialog dialog(this);
    dialog.setWindowTitle(QStringLiteral("Лог установки - %1").arg(m_hosts.value(iid)));
    dialog.resize(720, 500);
    auto *layout = new QVBoxLayout(&dialog);
    auto *edit = new QPlainTextEdit;
    edit->setReadOnly(true);
    edit->setStyleSheet(QStringLiteral("font-family: monospace;"));
    const QStringList info = m_info.value(iid);
    if (!info.isEmpty()) {
        edit->appendPlainText(QStringLiteral("=== Подключение ==="));
        for (const QString &line : info)
            edit->appendPlainText(line);
        edit->appendPlainText(QString());
    }
    for (const auto &[service, label] : remoteServices()) {
        if (m_outputs.value(iid).contains(service)) {
            edit->appendPlainText(QStringLiteral("=== %1 ===").arg(label));
            edit->appendPlainText(m_outputs.value(iid).value(service));
            edit->appendPlainText(QString());
        }
    }
    layout->addWidget(edit);
    dialog.exec();
}

} // namespace dno
