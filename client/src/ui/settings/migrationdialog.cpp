#include "ui/settings/migrationdialog.h"

#include "core/coreconnection.h"
#include "core/sessionuser.h"
#include "ui/common/centeredcheck.h"

#include <QComboBox>
#include <QDialogButtonBox>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QTableWidget>
#include <QVBoxLayout>

namespace dno {

namespace {

const QList<QPair<QString, QString>> &items()
{
    static const QList<QPair<QString, QString>> list{
        {QStringLiteral("settings"), QStringLiteral("Настройки")},
        {QStringLiteral("hosts"), QStringLiteral("Хосты")},
        {QStringLiteral("commands"), QStringLiteral("Задачи")},
    };
    return list;
}

constexpr Qt::ItemFlags CheckableFlags = Qt::ItemIsEnabled | Qt::ItemIsUserCheckable;

} // namespace

MigrationWidget::MigrationWidget(CoreConnection *connection, QWidget *parent) : QWidget(parent), m_connection(connection)
{
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    auto *sourceRow = new QHBoxLayout;
    m_source = new QLineEdit;
    m_source->setPlaceholderText(QStringLiteral("Каталог или файл data.db"));
    auto *browse = new QPushButton(QStringLiteral("Каталог…"));
    auto *database = new QPushButton(QStringLiteral("Файл базы…"));
    auto *find = new QPushButton(QStringLiteral("Найти"));
    sourceRow->addWidget(new QLabel(QStringLiteral("Источник:")));
    sourceRow->addWidget(m_source, 1);
    sourceRow->addWidget(browse);
    sourceRow->addWidget(database);
    sourceRow->addWidget(find);
    layout->addLayout(sourceRow);

    m_table = new QTableWidget(int(items().size()), 4);
    m_table->setHorizontalHeaderLabels(
        {QStringLiteral("Данные"), QStringLiteral("Найдено"), QStringLiteral("Удалить файл"), QStringLiteral("Ошибка")});
    m_table->horizontalHeaderItem(RemoveColumn)
        ->setToolTip(QStringLiteral("Удалить файл прежней версии после переноса (только файлы dno-tool, база другой копии не меняется)"));
    m_table->horizontalHeader()->setSectionResizeMode(ItemColumn, QHeaderView::ResizeToContents);
    m_table->horizontalHeader()->setSectionResizeMode(FoundColumn, QHeaderView::ResizeToContents);
    m_table->horizontalHeader()->setSectionResizeMode(RemoveColumn, QHeaderView::ResizeToContents);
    m_table->horizontalHeader()->setStretchLastSection(true);
    m_table->verticalHeader()->setVisible(false);
    m_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_table->setSelectionMode(QAbstractItemView::NoSelection);
    m_table->setItemDelegateForColumn(RemoveColumn, new CenteredCheckDelegate(m_table));
    for (int row = 0; row < items().size(); ++row) {
        auto *item = new QTableWidgetItem(items().at(row).second);
        item->setData(Qt::UserRole, items().at(row).first);
        item->setFlags(CheckableFlags);
        item->setCheckState(Qt::Unchecked);
        m_table->setItem(row, ItemColumn, item);
        m_table->setItem(row, FoundColumn, new QTableWidgetItem);
        auto *remove = new QTableWidgetItem;
        remove->setFlags(Qt::NoItemFlags);
        remove->setCheckState(Qt::Unchecked);
        m_table->setItem(row, RemoveColumn, remove);
        m_table->setItem(row, ErrorColumn, new QTableWidgetItem);
    }
    layout->addWidget(m_table);

    auto *modeRow = new QHBoxLayout;
    m_mode = new QComboBox;
    m_mode->addItem(QStringLiteral("Добавить к текущим данным"), QStringLiteral("merge"));
    m_mode->addItem(QStringLiteral("Заменить текущие данные"), QStringLiteral("replace"));
    m_mode->setToolTip(QStringLiteral("Добавить: хосты с новыми адресами, задачи слиянием, настройки - только "
                                      "отсутствующие разделы.\nЗаменить: выбранные данные заменяются целиком."));
    modeRow->addWidget(new QLabel(QStringLiteral("Режим:")));
    modeRow->addWidget(m_mode, 1);
    layout->addLayout(modeRow);

    m_status = new QLabel;
    m_status->setWordWrap(true);
    layout->addWidget(m_status);
    m_report = new QPlainTextEdit;
    m_report->setReadOnly(true);
    m_report->setPlaceholderText(QStringLiteral("Отчёт о переносе"));
    layout->addWidget(m_report, 1);

    connect(find, &QPushButton::clicked, this, &MigrationWidget::scan);
    connect(m_source, &QLineEdit::returnPressed, this, &MigrationWidget::scan);
    connect(browse, &QPushButton::clicked, this, [this] {
        const QString dir = QFileDialog::getExistingDirectory(this, QStringLiteral("Каталог с данными"), m_source->text());
        if (!dir.isEmpty())
            setSource(dir);
    });
    connect(database, &QPushButton::clicked, this, [this] {
        const QString path = QFileDialog::getOpenFileName(this, QStringLiteral("База другой копии программы"),
                                                          m_source->text(), QStringLiteral("База (data.db);;Все файлы (*)"));
        if (!path.isEmpty())
            setSource(path);
    });
    connect(m_table, &QTableWidget::itemChanged, this, [this](QTableWidgetItem *item) {
        if (item->column() == ItemColumn || item->column() == RemoveColumn) {
            emit selectionChanged();
            emit stateChanged();
        }
    });
}

void MigrationWidget::requestDefaults(CoreConnection *connection, QObject *context, CoreConnection::Callback callback)
{
    // Клиент от root поверх сеанса (pkexec, sudo): профиль - у пользователя сеанса, а не у root.
    const auto user = sessionuser::elevated();
    const QString home = user ? user->home : QDir::homePath();
    connection->request(QByteArrayLiteral("GET"), QStringLiteral("/migration/defaults"), QJsonValue(),
                        {{QStringLiteral("home"), QDir::fromNativeSeparators(home)}}, context, std::move(callback));
}

void MigrationWidget::setSource(const QString &source)
{
    m_source->setText(QDir::toNativeSeparators(source));
    scan();
}

void MigrationWidget::scan()
{
    m_scanned = false;
    emit stateChanged();
    m_status->setText(QStringLiteral("Поиск данных…"));
    m_connection->request(QByteArrayLiteral("POST"), QStringLiteral("/migration/scan"),
                          QJsonObject{{QStringLiteral("source"), QDir::fromNativeSeparators(m_source->text().trimmed())}}, {},
                          this, [this](const ApiResult &result) {
                              if (!result.ok) {
                                  m_status->setText(result.message);
                                  return;
                              }
                              applyScan(result.object());
                          });
}

void MigrationWidget::applyScan(const QJsonObject &data)
{
    // Поиск с пустым полем идёт по источнику по умолчанию: показать его, чтобы перенос брал тот же.
    if (m_source->text().trimmed().isEmpty())
        m_source->setText(QDir::toNativeSeparators(data.value(QStringLiteral("source")).toString()));
    const QJsonObject found = data.value(QStringLiteral("items")).toObject();
    {
        QSignalBlocker block(m_table);
        bool any = false;
        for (int row = 0; row < m_table->rowCount(); ++row) {
            const QString key = m_table->item(row, ItemColumn)->data(Qt::UserRole).toString();
            const QJsonObject item = found.value(key).toObject();
            const bool present = item.value(QStringLiteral("found")).toBool();
            m_table->item(row, ItemColumn)->setCheckState(present && m_checkFound ? Qt::Checked : Qt::Unchecked);
            m_table->item(row, ItemColumn)->setFlags(present ? CheckableFlags : Qt::NoItemFlags);
            m_table->item(row, FoundColumn)->setText(present ? item.value(QStringLiteral("summary")).toString() : QStringLiteral("нет"));
            m_table->item(row, ErrorColumn)->setText(item.value(QStringLiteral("error")).toString());
            // Удалить можно и нечитаемый файл: переносить из него нечего, а мешать он будет.
            const QString file = item.value(QStringLiteral("file")).toString();
            QTableWidgetItem *remove = m_table->item(row, RemoveColumn);
            remove->setData(Qt::UserRole, file);
            remove->setCheckState(Qt::Unchecked);
            remove->setFlags(file.isEmpty() ? Qt::NoItemFlags : CheckableFlags);
            remove->setToolTip(file.isEmpty() ? QString() : QStringLiteral("Удалить %1 после переноса").arg(QDir::toNativeSeparators(file)));
            any = any || present;
        }
        QStringList lines;
        const QString error = data.value(QStringLiteral("error")).toString();
        if (!error.isEmpty())
            lines << error;
        for (const QJsonValue &warning : data.value(QStringLiteral("warnings")).toArray())
            lines << warning.toString();
        const QString kind = data.value(QStringLiteral("kind")).toString() == QLatin1String("database")
                                 ? QStringLiteral("база программы") : QStringLiteral("файлы dno-tool");
        m_status->setText(any ? QStringLiteral("Найдено (%1). %2").arg(kind, lines.join(QLatin1Char(' ')))
                              : QStringLiteral("Данных для переноса не найдено. %1").arg(lines.join(QLatin1Char(' '))));
    }
    m_scanned = true;
    emit selectionChanged();
    emit stateChanged();
}

bool MigrationWidget::hasSelection() const
{
    for (int row = 0; row < m_table->rowCount(); ++row) {
        if (m_table->item(row, ItemColumn)->checkState() == Qt::Checked
            || m_table->item(row, RemoveColumn)->checkState() == Qt::Checked)
            return true;
    }
    return false;
}

void MigrationWidget::setBusy(bool busy)
{
    m_busy = busy;
    emit stateChanged();
}

void MigrationWidget::run(std::function<void(bool)> done)
{
    const auto fail = [&done] {
        if (done)
            done(false);
    };
    if (m_busy)
        return fail();
    const QString mode = m_mode->currentData().toString();
    QJsonObject modes;
    QStringList files;
    for (int row = 0; row < m_table->rowCount(); ++row) {
        if (m_table->item(row, ItemColumn)->checkState() == Qt::Checked)
            modes.insert(m_table->item(row, ItemColumn)->data(Qt::UserRole).toString(), mode);
        if (m_table->item(row, RemoveColumn)->checkState() == Qt::Checked)
            files << QDir::toNativeSeparators(m_table->item(row, RemoveColumn)->data(Qt::UserRole).toString());
    }
    if (modes.isEmpty() && files.isEmpty())
        return fail();
    QStringList questions;
    if (!modes.isEmpty() && mode == QLatin1String("replace"))
        questions << QStringLiteral("Выбранные данные будут заменены.");
    if (!files.isEmpty())
        questions << (modes.isEmpty() ? QStringLiteral("Файлы прежней версии будут удалены:\n%1")
                                      : QStringLiteral("После переноса файлы прежней версии будут удалены:\n%1"))
                         .arg(files.join(QLatin1Char('\n')));
    if (!questions.isEmpty()
        && QMessageBox::question(this, QStringLiteral("Миграция данных"),
                                 questions.join(QStringLiteral("\n\n")) + QStringLiteral("\n\nПродолжить?"))
               != QMessageBox::Yes)
        return fail();
    if (modes.isEmpty()) {
        finish({}, done);
        return;
    }
    setBusy(true);
    m_status->setText(QStringLiteral("Перенос…"));
    m_connection->request(QByteArrayLiteral("POST"), QStringLiteral("/migration/run"),
                          QJsonObject{{QStringLiteral("source"), QDir::fromNativeSeparators(m_source->text().trimmed())},
                                      {QStringLiteral("modes"), modes}},
                          {}, this, [this, done](const ApiResult &result) {
                              setBusy(false);
                              if (!result.ok) {
                                  m_status->setText(result.message);
                                  if (done)
                                      done(false);
                                  return;
                              }
                              QStringList report;
                              for (const QJsonValue &line : result.object().value(QStringLiteral("report")).toArray())
                                  report << line.toString();
                              finish(report, done);
                          });
}

void MigrationWidget::finish(const QStringList &moved, const std::function<void(bool)> &done)
{
    // Файлы удаляются только после успешного переноса: при отказе ядра они остаются источником.
    QStringList report = moved;
    report << removeFiles();
    m_report->setPlainText(report.join(QLatin1Char('\n')));
    m_status->setText(moved.isEmpty() ? QStringLiteral("Готово.") : QStringLiteral("Перенос выполнен."));
    emit migrated(report);
    emit stateChanged();
    if (done)
        done(true);
}

QStringList MigrationWidget::removeFiles()
{
    QStringList report;
    QSignalBlocker block(m_table);
    for (int row = 0; row < m_table->rowCount(); ++row) {
        QTableWidgetItem *remove = m_table->item(row, RemoveColumn);
        if (remove->checkState() != Qt::Checked)
            continue;
        const QString path = remove->data(Qt::UserRole).toString();
        QFile file(path);
        if (!file.exists() || file.remove()) {
            report << QStringLiteral("Удалён файл %1").arg(QDir::toNativeSeparators(path));
            // Источника этого вида больше нет: строка не предлагает ни переноса, ни удаления.
            remove->setCheckState(Qt::Unchecked);
            remove->setFlags(Qt::NoItemFlags);
            remove->setData(Qt::UserRole, QString());
            m_table->item(row, ItemColumn)->setCheckState(Qt::Unchecked);
            m_table->item(row, ItemColumn)->setFlags(Qt::NoItemFlags);
            m_table->item(row, FoundColumn)->setText(QStringLiteral("файл удалён"));
        } else {
            report << QStringLiteral("Файл %1 не удалён: %2").arg(QDir::toNativeSeparators(path), file.errorString());
        }
    }
    return report;
}

MigrationDialog::MigrationDialog(CoreConnection *connection, QWidget *parent) : QDialog(parent)
{
    setWindowTitle(QStringLiteral("Миграция данных"));
    setSizeGripEnabled(true);
    resize(680, 480);
    auto *layout = new QVBoxLayout(this);
    auto *intro = new QLabel(QStringLiteral(
        "Перенос данных в текущее хранилище из каталога dno-tool (settings.json, hosts.json, commands.json) "
        "или из базы другой копии программы (data.db). Источник не изменяется, если не отмечено «Удалить файл»."));
    intro->setWordWrap(true);
    layout->addWidget(intro);
    m_widget = new MigrationWidget(connection, this);
    layout->addWidget(m_widget, 1);

    auto *buttons = new QDialogButtonBox;
    m_run = buttons->addButton(QStringLiteral("Перенести"), QDialogButtonBox::AcceptRole);
    buttons->addButton(QStringLiteral("Закрыть"), QDialogButtonBox::RejectRole);
    m_run->setEnabled(false);
    layout->addWidget(buttons);

    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    connect(m_run, &QPushButton::clicked, this, &MigrationDialog::run);
    connect(m_widget, &MigrationWidget::stateChanged, this, [this] { m_run->setEnabled(m_widget->canRun()); });
    connect(m_widget, &MigrationWidget::migrated, this, &MigrationDialog::migrated);

    requestDefaults(connection, this, [this](const ApiResult &result) {
        if (result.ok && sourceEdit()->text().isEmpty())
            setSource(result.object().value(QStringLiteral("source")).toString());
    });
}

} // namespace dno
