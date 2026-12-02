#include "ui/settings/migrationdialog.h"

#include "core/coreconnection.h"
#include "core/sessionuser.h"

#include <QComboBox>
#include <QDialogButtonBox>
#include <QDir>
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

} // namespace

MigrationDialog::MigrationDialog(CoreConnection *connection, QWidget *parent) : QDialog(parent), m_connection(connection)
{
    setWindowTitle(QStringLiteral("Миграция данных"));
    setSizeGripEnabled(true);
    resize(640, 480);
    auto *layout = new QVBoxLayout(this);
    auto *intro = new QLabel(QStringLiteral(
        "Перенос данных в текущее хранилище из каталога dno-tool (settings.json, hosts.json, commands.json) "
        "или из базы другой копии программы (data.db). Источник не изменяется."));
    intro->setWordWrap(true);
    layout->addWidget(intro);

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

    m_table = new QTableWidget(items().size(), 3);
    m_table->setHorizontalHeaderLabels({QStringLiteral("Данные"), QStringLiteral("Найдено"), QStringLiteral("Ошибка")});
    m_table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    m_table->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    m_table->horizontalHeader()->setStretchLastSection(true);
    m_table->verticalHeader()->setVisible(false);
    m_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_table->setSelectionMode(QAbstractItemView::NoSelection);
    for (int row = 0; row < items().size(); ++row) {
        auto *item = new QTableWidgetItem(items().at(row).second);
        item->setData(Qt::UserRole, items().at(row).first);
        item->setFlags(Qt::ItemIsEnabled | Qt::ItemIsUserCheckable);
        item->setCheckState(Qt::Unchecked);
        m_table->setItem(row, 0, item);
        m_table->setItem(row, 1, new QTableWidgetItem);
        m_table->setItem(row, 2, new QTableWidgetItem);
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

    auto *buttons = new QDialogButtonBox;
    m_run = buttons->addButton(QStringLiteral("Перенести"), QDialogButtonBox::AcceptRole);
    buttons->addButton(QStringLiteral("Закрыть"), QDialogButtonBox::RejectRole);
    m_run->setEnabled(false);
    layout->addWidget(buttons);

    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    connect(m_run, &QPushButton::clicked, this, &MigrationDialog::run);
    connect(find, &QPushButton::clicked, this, &MigrationDialog::scan);
    connect(m_source, &QLineEdit::returnPressed, this, &MigrationDialog::scan);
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
        if (item->column() != 0)
            return;
        bool any = false;
        for (int row = 0; row < m_table->rowCount(); ++row)
            any = any || m_table->item(row, 0)->checkState() == Qt::Checked;
        m_run->setEnabled(m_scanned && any);
    });

    requestDefaults(m_connection, this, [this](const ApiResult &result) {
        if (result.ok && m_source->text().isEmpty())
            setSource(result.object().value(QStringLiteral("source")).toString());
    });
}

void MigrationDialog::requestDefaults(CoreConnection *connection, QObject *context, CoreConnection::Callback callback)
{
    // Клиент от root поверх сеанса (pkexec, sudo): профиль - у пользователя сеанса, а не у root.
    const auto user = sessionuser::elevated();
    const QString home = user ? user->home : QDir::homePath();
    connection->request(QByteArrayLiteral("GET"), QStringLiteral("/migration/defaults"), QJsonValue(),
                        {{QStringLiteral("home"), QDir::fromNativeSeparators(home)}}, context, std::move(callback));
}

void MigrationDialog::setSource(const QString &source)
{
    m_source->setText(QDir::toNativeSeparators(source));
    scan();
}

void MigrationDialog::scan()
{
    m_scanned = false;
    m_run->setEnabled(false);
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

void MigrationDialog::applyScan(const QJsonObject &data)
{
    // Поиск с пустым полем идёт по источнику по умолчанию: показать его, чтобы перенос брал тот же.
    if (m_source->text().trimmed().isEmpty())
        m_source->setText(QDir::toNativeSeparators(data.value(QStringLiteral("source")).toString()));
    const QJsonObject found = data.value(QStringLiteral("items")).toObject();
    QSignalBlocker block(m_table);
    bool any = false;
    for (int row = 0; row < m_table->rowCount(); ++row) {
        const QString key = m_table->item(row, 0)->data(Qt::UserRole).toString();
        const QJsonObject item = found.value(key).toObject();
        const bool present = item.value(QStringLiteral("found")).toBool();
        m_table->item(row, 0)->setCheckState(present ? Qt::Checked : Qt::Unchecked);
        m_table->item(row, 0)->setFlags(present ? (Qt::ItemIsEnabled | Qt::ItemIsUserCheckable) : Qt::NoItemFlags);
        m_table->item(row, 1)->setText(present ? item.value(QStringLiteral("summary")).toString() : QStringLiteral("нет"));
        m_table->item(row, 2)->setText(item.value(QStringLiteral("error")).toString());
        any = any || present;
    }
    m_scanned = true;
    m_run->setEnabled(any);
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

void MigrationDialog::run()
{
    const QString mode = m_mode->currentData().toString();
    QJsonObject modes;
    for (int row = 0; row < m_table->rowCount(); ++row) {
        if (m_table->item(row, 0)->checkState() == Qt::Checked)
            modes.insert(m_table->item(row, 0)->data(Qt::UserRole).toString(), mode);
    }
    if (modes.isEmpty())
        return;
    if (mode == QLatin1String("replace")
        && QMessageBox::question(this, windowTitle(), QStringLiteral("Выбранные данные будут заменены. Продолжить?"))
               != QMessageBox::Yes)
        return;
    m_run->setEnabled(false);
    m_status->setText(QStringLiteral("Перенос…"));
    m_connection->request(QByteArrayLiteral("POST"), QStringLiteral("/migration/run"),
                          QJsonObject{{QStringLiteral("source"), QDir::fromNativeSeparators(m_source->text().trimmed())},
                                      {QStringLiteral("modes"), modes}},
                          {}, this, [this](const ApiResult &result) {
                              m_run->setEnabled(true);
                              if (!result.ok) {
                                  m_status->setText(result.message);
                                  return;
                              }
                              QStringList report;
                              for (const QJsonValue &line : result.object().value(QStringLiteral("report")).toArray())
                                  report << line.toString();
                              m_report->setPlainText(report.join(QLatin1Char('\n')));
                              m_status->setText(QStringLiteral("Перенос выполнен."));
                              emit migrated(report);
                          });
}

} // namespace dno
