#include "ui/commands/scriptdialogs.h"

#include "ui/commands/scripteditor.h"

#include <QAction>
#include <QDialogButtonBox>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonObject>
#include <QLabel>
#include <QMenu>
#include <QPushButton>
#include <QTableWidget>
#include <QVBoxLayout>

#include <optional>

namespace dno {

const QList<std::pair<QString, QString>> &standardParams()
{
    static const QList<std::pair<QString, QString>> params{
        {QStringLiteral("%name%"), QStringLiteral("Имя устройства (псевдоним)")},
        {QStringLiteral("%login%"), QStringLiteral("Логин пользователя (из устройства или конфига)")},
        {QStringLiteral("%user%"), QStringLiteral("Логин пользователя (синоним %login%)")},
        {QStringLiteral("%username%"), QStringLiteral("Логин пользователя (синоним %login%)")},
        {QStringLiteral("%hostname%"), QStringLiteral("Хост устройства")},
        {QStringLiteral("%host%"), QStringLiteral("Хост устройства (синоним %hostname%)")},
        {QStringLiteral("%ip%"), QStringLiteral("IP-адрес устройства (синоним %host%)")},
        {QStringLiteral("%port%"), QStringLiteral("Порт SSH устройства")},
        {QStringLiteral("%password%"), QStringLiteral("Пароль пользователя")},
        {QStringLiteral("%pass%"), QStringLiteral("Пароль пользователя (синоним %password%)")},
        {QStringLiteral("%date%"), QStringLiteral("Текущая дата в формате YYYY.MM.DD")},
        {QStringLiteral("%time%"), QStringLiteral("Текущее время в формате HHMMSS")},
        {QStringLiteral("%timestamp%"), QStringLiteral("Временная метка в формате YYYY.MM.DD_HHMMSS")},
        {QStringLiteral("%mac%"), QStringLiteral("MAC-адрес устройства")},
        {QStringLiteral("%active_user%"), QStringLiteral("Владелец активного графического сеанса (SFTP и SSH-шаги)")},
        {QStringLiteral("%active_home%"),
         QStringLiteral("Домашний каталог владельца активного сеанса (SFTP и SSH-шаги)")},
        {QStringLiteral("%sudo%"), QStringLiteral("Повышение прав согласно настройкам SSH")},
    };
    return params;
}

// --- ParamsHelpDialog -------------------------------------------------------------------

ParamsHelpDialog::ParamsHelpDialog(QWidget *parent, const QStringList &customParams) : QDialog(parent)
{
    setSizeGripEnabled(true);
    setWindowTitle(QStringLiteral("Справка по параметрам"));
    setMinimumSize(500, 400);
    auto *layout = new QVBoxLayout(this);
    auto *description = new QLabel(QStringLiteral("Параметры автоматически заменяются на значения при выполнении команды.\n"
                                                  "Используйте %имя% для вставки значения."));
    description->setWordWrap(true);
    layout->addWidget(description);
    auto *fileHelp = new QLabel(QStringLiteral(
        "Для выбора файла перед запуском выберите тип «Файл» в редакторе параметра задачи "
        "и используйте %paramN% в пути источника SFTP. "
        "%paramN:filename% - имя файла без локального пути; "
        "%paramN:filename:base64% - это имя в Base64 для shell. "
        "Например: %param1%::%login%@%hostname%:%active_home%/document.pdf. "
        "Активный пользователь определяется на Linux; права передачи остаются у SSH-пользователя. "
        "В SSH-шаге без «Окружения рабочего стола» %active_user% и %active_home% позволяют "
        "работать с файлами этого пользователя от root."));
    fileHelp->setWordWrap(true);
    layout->addWidget(fileHelp);

    m_table = new QTableWidget;
    m_table->setColumnCount(2);
    m_table->setHorizontalHeaderLabels({QStringLiteral("Параметр"), QStringLiteral("Описание")});
    m_table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Fixed);
    m_table->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
    m_table->setColumnWidth(0, 120);
    m_table->verticalHeader()->setVisible(false);
    m_table->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_table->setSelectionMode(QAbstractItemView::NoSelection);
    m_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    layout->addWidget(m_table);
    auto addRow = [this](const QString &param, const QString &text) {
        const int row = m_table->rowCount();
        m_table->insertRow(row);
        auto *item = new QTableWidgetItem(param);
        item->setTextAlignment(Qt::AlignCenter);
        m_table->setItem(row, 0, item);
        m_table->setItem(row, 1, new QTableWidgetItem(text));
    };
    for (const auto &[param, text] : standardParams())
        addRow(param, text);
    for (int i = 0; i < customParams.size(); ++i)
        addRow(QStringLiteral("%param%1%").arg(i + 1), customParams.at(i));

    auto *close = new QPushButton(QStringLiteral("Закрыть"));
    connect(close, &QPushButton::clicked, this, &QDialog::accept);
    layout->addWidget(close);
}

// --- BashViewerDialog -------------------------------------------------------------------

BashViewerDialog::BashViewerDialog(QWidget *parent, const QString &initialText) : QDialog(parent)
{
    setSizeGripEnabled(true);
    setWindowTitle(QStringLiteral("Просмотр скрипта"));
    setMinimumSize(700, 440);
    resize(960, 640);
    auto *layout = new QVBoxLayout(this);
    m_scriptEditor = new ScriptEditor(this, true);
    // Только меню просмотра и навигации: «Поиск» и «Вид». Сочетания клавиш скрытых
    // меню продолжают работать: их действия добавлены в виджет.
    m_scriptEditor->actionsMenu()->menuAction()->setVisible(false);
    m_scriptEditor->settingsMenu()->menuAction()->setVisible(false);
    m_scriptEditor->replaceAction()->setVisible(false);
    m_scriptEditor->editor()->setPlainText(initialText);
    layout->addWidget(m_scriptEditor);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::accept);
    layout->addWidget(buttons);
}

ShellCodeEditor *BashViewerDialog::editor() const
{
    return m_scriptEditor->editor();
}

// --- Информация о задаче ------------------------------------------------------------------

QString taskInfoText(const QJsonObject &task, int defaultTimeout)
{
    Q_UNUSED(defaultTimeout);
    const QString name = task.contains(QStringLiteral("name")) ? task.value(QStringLiteral("name")).toString()
                                                                : QStringLiteral("N/A");
    const QString description = task.contains(QStringLiteral("description"))
                                    ? task.value(QStringLiteral("description")).toString()
                                    : QStringLiteral("Нет описания.");
    QStringList params;
    for (const QJsonValue &value : task.value(QStringLiteral("params")).toArray())
        params.append(value.toString());
    QString timeout = QStringLiteral("N/A");
    if (task.contains(QStringLiteral("timeout"))) {
        const QJsonValue value = task.value(QStringLiteral("timeout"));
        const double number = value.toDouble();
        timeout = number == double(qint64(number)) ? QString::number(qint64(number)) : QString::number(number);
    }
    const bool desktopDefault = task.value(QStringLiteral("desktop_session")).toBool(false);
    QStringList steps;
    const QJsonArray commands = task.value(QStringLiteral("commands")).toArray();
    for (int i = 0; i < commands.size(); ++i) {
        // Старый строковый шаг: тип по префиксу.
        QString type;
        QString text;
        bool background = false;
        std::optional<bool> desktop;
        if (commands.at(i).isString()) {
            text = commands.at(i).toString();
            type = text.startsWith(QLatin1String("sftp"))    ? QStringLiteral("sftp")
                   : text.startsWith(QLatin1String("local")) ? QStringLiteral("local")
                                                             : QStringLiteral("ssh");
        } else {
            const QJsonObject step = commands.at(i).toObject();
            type = step.value(QStringLiteral("type")).toString(QStringLiteral("ssh"));
            text = step.value(QStringLiteral("text")).toString();
            background = step.value(QStringLiteral("background")).toBool(false);
            if (step.value(QStringLiteral("desktop_session")).isBool())
                desktop = step.value(QStringLiteral("desktop_session")).toBool();
        }
        QString details = QStringLiteral("# Шаг %1: %2\n").arg(i + 1).arg(type.toUpper());
        if (type == QLatin1String("ssh")) {
            const bool inDesktop = desktop.value_or(desktopDefault);
            details += QStringLiteral("# Запуск в среде пользователя: %1\n").arg(inDesktop ? QStringLiteral("Да") : QStringLiteral("Нет"));
            details += QStringLiteral("# Фоновый запуск: %1\n").arg(background ? QStringLiteral("Да") : QStringLiteral("Нет"));
        }
        steps.append(details + text);
    }
    const QString session = task.value(QStringLiteral("session")).toBool(false)
                                ? QStringLiteral("Одна SSH-сессия на задачу")
                                : QStringLiteral("Отдельная SSH-сессия на каждый шаг");
    return QStringLiteral("# Имя команды: %1\n# Описание: %2\n# Параметры: %3\n# Таймаут: %4 сек.\n# Сессия: %5\n\n%6")
        .arg(name, description, params.join(QStringLiteral(", ")), timeout, session, steps.join(QStringLiteral("\n\n")));
}

} // namespace dno
