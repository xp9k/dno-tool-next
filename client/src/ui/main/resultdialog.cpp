#include "ui/main/resultdialog.h"

#include "ui/main/jobcontroller.h"
#include "ui/common/viewstate.h"

#include <QCheckBox>
#include <QFontDatabase>
#include <QFontMetrics>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QScrollBar>
#include <QTextCursor>
#include <QTextDocument>
#include <QTextEdit>
#include <QTextOption>
#include <QVBoxLayout>

namespace dno {

namespace {

const QStringList TerminalStatuses{QStringLiteral("Успех"), QStringLiteral("Неудача"), QStringLiteral("Отменено"),
                                   QStringLiteral("Потеря связи")};
// Живой вывод обновляется по таймеру; старые строки документа вытесняются.
constexpr int LiveRenderIntervalMs = 100;
constexpr int LiveMaxLines = 50'000;
// Окно показывает начало и конец очень длинного вывода (раскладка QTextEdit
// при автопрокрутке занимает около 300 мс на 1 Ми символов).
constexpr qsizetype DisplayMaxChars = 1536 * 1024;
constexpr qsizetype DisplayHeadChars = 256 * 1024;
// Большой конец документа быстрее заменить целиком.
constexpr qsizetype InsertTailMaxChars = 128 * 1024;

} // namespace

QString CommandResultDialog::limitForDisplay(const QString &text)
{
    if (text.size() <= DisplayMaxChars)
        return text;
    const qsizetype skipped = text.size() - DisplayMaxChars;
    return text.left(DisplayHeadChars) +
           QStringLiteral("\n[… пропущено %1 символов; полный текст: «Сохранить текущий результат» в меню таблицы …]\n")
               .arg(skipped) +
           text.right(DisplayMaxChars - DisplayHeadChars);
}

CommandResultDialog::CommandResultDialog(const QString &hostname, const QString &output, const QString &status,
                                         JobController *jobs, const QString &iid, QWidget *parent)
    // Окно без родителя.
    : QDialog(nullptr), m_iid(iid), m_jobs(jobs)
{
    Q_UNUSED(parent);
    setSizeGripEnabled(true);
    m_terminal = TerminalStatuses.contains(status);
    // Перенос строк общий для всех окон вывода и переживает перезапуск.
    m_wrapLines = ViewState().get(QStringLiteral("command_result"), QStringLiteral("wrap_lines"), false).toBool();
    connect(this, &QDialog::finished, this, &CommandResultDialog::closeUpdates);
    setWindowTitle(QStringLiteral("Результат выполнения команды на %1").arg(hostname));

    auto *layout = new QVBoxLayout;
    auto *info = new QHBoxLayout;
    info->addWidget(new QLabel(QStringLiteral("Хост: %1").arg(hostname)));
    info->addStretch();
    m_statusLabel = new QLabel(QStringLiteral("Статус: %1").arg(status));
    info->addWidget(m_statusLabel);
    layout->addLayout(info);

    // Консольный вид: моноширинный шрифт, перенос выключен, табуляция в 8 позиций.
    m_text = new QTextEdit;
    m_text->setReadOnly(true);
#ifdef Q_OS_WIN
    m_font = QFontDatabase::systemFont(QFontDatabase::FixedFont);
#else
    m_font = QFont(QStringLiteral("DejaVu Sans Mono"));
#endif
    m_font.setStyleHint(QFont::TypeWriter);
    m_font.setFixedPitch(true);
    m_text->setFont(m_font);
    m_text->document()->setDefaultFont(m_font);
    m_format.setFont(m_font);
    m_text->setWordWrapMode(QTextOption::WrapAnywhere);
    m_text->setLineWrapMode(QTextEdit::NoWrap);
    m_text->setTabStopDistance(QFontMetrics(m_text->font()).horizontalAdvance(QLatin1Char(' ')) * 8);
    m_output.reset(limitForDisplay(output));
    m_text->setPlainText(m_output.text());
    m_output.drainCompleted();
    // Журнал отмены окну только для чтения не нужен.
    m_text->setUndoRedoEnabled(false);
    m_renderedTail = m_output.currentLine();
    m_renderTimer.setSingleShot(true);
    connect(&m_renderTimer, &QTimer::timeout, this, &CommandResultDialog::flushPendingOutput);
    m_text->setFont(m_font);
    m_text->document()->setDefaultFont(m_font);
    layout->addWidget(m_text);

    // Ввод для интерактивных команд; контейнер схлопывается при скрытии.
    m_input = new QLineEdit;
    m_input->setPlaceholderText(QStringLiteral("Введите текст и нажмите Enter (или просто Enter для подтверждения)…"));
    m_send = new QPushButton(QStringLiteral("Отправить"));
    connect(m_send, &QPushButton::clicked, this, &CommandResultDialog::onSendInput);
    connect(m_input, &QLineEdit::returnPressed, this, &CommandResultDialog::onSendInput);
    m_inputContainer = new QWidget;
    auto *inputLayout = new QHBoxLayout(m_inputContainer);
    inputLayout->setContentsMargins(0, 0, 0, 0);
    inputLayout->addWidget(m_input, 1);
    inputLayout->addWidget(m_send);
    layout->addWidget(m_inputContainer);

    m_scroll = new QCheckBox(QStringLiteral("Авто прокрутка"));
    m_scroll->setChecked(true);
    m_wrap = new QCheckBox(QStringLiteral("Перенос строк"));
    m_wrap->setToolTip(QStringLiteral("Переносить строки, которые не помещаются в ширину поля"));
    m_wrap->setChecked(m_wrapLines);
    connect(m_wrap, &QCheckBox::toggled, this, &CommandResultDialog::onWrapToggled);
    applyWrap(m_wrapLines);
    auto *close = new QPushButton(QStringLiteral("Закрыть"));
    connect(close, &QPushButton::clicked, this, &QDialog::reject);
    auto *buttons = new QHBoxLayout;
    buttons->addWidget(m_scroll, 0, Qt::AlignLeft);
    buttons->addSpacing(16);
    buttons->addWidget(m_wrap, 0, Qt::AlignLeft);
    buttons->addStretch();
    buttons->addWidget(close);
    layout->addLayout(buttons);
    setLayout(layout);
    resize(680, 400);

    // Окно для завершённой команды: ввод не нужен.
    if (m_terminal)
        setInputVisible(false);

    if (m_jobs) {
        connect(m_jobs, &JobController::progress, this, &CommandResultDialog::updateOutput);
        connect(m_jobs, &JobController::resultReady, this, &CommandResultDialog::resultReady);
        connect(m_jobs, &JobController::inputWaitChanged, this, &CommandResultDialog::setInputWaitChanged);
    }
}

void CommandResultDialog::updateOutput(const QString &iid, const QString &chunk)
{
    if (m_terminal || m_updatesClosed || iid != m_iid || chunk.isEmpty())
        return;
    m_pending.append(chunk);
    if (!m_renderTimer.isActive())
        m_renderTimer.start(LiveRenderIntervalMs);
    if (m_statusLabel->text() != QStringLiteral("Статус: Ожидание ввода"))
        m_statusLabel->setText(QStringLiteral("Статус: Выполнение"));
}

void CommandResultDialog::flushPendingOutput()
{
    m_renderTimer.stop();
    if (m_pending.isEmpty())
        return;
    const QString pending = m_pending.join(QString());
    m_pending.clear();
    if (m_terminal || m_updatesClosed)
        return;
    m_output.feed(pending);
    renderOutput();
}

void CommandResultDialog::setInputWaitChanged(const QString &iid, bool waiting)
{
    if (m_terminal || m_updatesClosed || iid != m_iid)
        return;
    // Приглашение должно появиться раньше статуса ожидания ввода.
    flushPendingOutput();
    m_statusLabel->setText(QStringLiteral("Статус: %1").arg(waiting ? QStringLiteral("Ожидание ввода")
                                                                     : QStringLiteral("Выполнение")));
}

void CommandResultDialog::renderOutput()
{
    // Дописываются новые строки, меняется только незавершённая последняя.
    const QStringList lines = m_output.drainCompleted();
    const QString tail = m_output.currentLine();
    if (lines.isEmpty() && tail == m_renderedTail)
        return;
    QTextDocument *document = m_text->document();
    if (document->maximumBlockCount() != LiveMaxLines)
        document->setMaximumBlockCount(LiveMaxLines);
    const int end = document->characterCount() - 1;
    replaceDocumentTail(end - int(m_renderedTail.size()), lines.join(QString()) + tail);
    m_renderedTail = tail;
}

void CommandResultDialog::renderFinalOutput()
{
    // Совпадающий текст не трогает позицию чтения.
    const QString text = m_output.text();
    QTextDocument *document = m_text->document();
    document->setMaximumBlockCount(0);
    const QString old = m_text->toPlainText();
    if (text != old) {
        qsizetype low = 0;
        qsizetype high = qMin(old.size(), text.size());
        while (low < high) {
            const qsizetype middle = (low + high + 1) / 2;
            if (QStringView(old).left(middle) == QStringView(text).left(middle))
                low = middle;
            else
                high = middle - 1;
        }
        if (text.size() - low > InsertTailMaxChars)
            replaceDocument(text);
        else
            replaceDocumentTail(int(low), text.mid(low));
    }
    m_output.drainCompleted();
    m_renderedTail = m_output.currentLine();
}

void CommandResultDialog::replaceDocument(const QString &text)
{
    QScrollBar *vertical = m_text->verticalScrollBar();
    QScrollBar *horizontal = m_text->horizontalScrollBar();
    const int scrollY = vertical->value();
    const int scrollX = horizontal->value();
    m_text->setPlainText(text);
    m_text->setFont(m_font);
    m_text->document()->setDefaultFont(m_font);
    if (m_scroll->isChecked()) {
        moveCursorToEnd();
    } else {
        vertical->setValue(scrollY);
        horizontal->setValue(scrollX);
    }
}

void CommandResultDialog::replaceDocumentTail(int offset, const QString &text)
{
    QTextCursor saved = m_text->textCursor();
    const int position = saved.position();
    const int anchor = saved.anchor();
    QScrollBar *vertical = m_text->verticalScrollBar();
    QScrollBar *horizontal = m_text->horizontalScrollBar();
    const int scrollY = vertical->value();
    const int scrollX = horizontal->value();
    QTextCursor cursor(m_text->document());
    cursor.setPosition(offset);
    cursor.movePosition(QTextCursor::End, QTextCursor::KeepAnchor);
    cursor.insertText(text, m_format);
    if (m_scroll->isChecked() && position == anchor) {
        moveCursorToEnd();
    } else {
        const int end = m_text->document()->characterCount() - 1;
        saved.setPosition(qMin(anchor, end));
        saved.setPosition(qMin(position, end), QTextCursor::KeepAnchor);
        m_text->setTextCursor(saved);
        vertical->setValue(scrollY);
        horizontal->setValue(scrollX);
    }
}

void CommandResultDialog::onSendInput()
{
    // Пустая отправка разрешена: для «нажмите Enter» уходит просто перевод строки.
    if (m_terminal || m_updatesClosed)
        return;
    const QString text = m_input->text();
    bool sent = false;
    if (m_jobs && !m_iid.isEmpty())
        sent = m_jobs->sendInput(m_iid, text);
    if (sent) {
        // Эхо ввода; пустой ввод показывается как ⏎.
        const QString echo = text.trimmed().isEmpty() ? QStringLiteral("⏎") : text;
        flushPendingOutput();
        m_output.feed(QStringLiteral("\n[stdin] %1\n").arg(echo));
        renderOutput();
    }
    m_input->clear();
}

void CommandResultDialog::resultReady(const QString &iid, bool success, const QString &output)
{
    if (m_terminal || m_updatesClosed || iid != m_iid)
        return;
    m_terminal = true;
    m_renderTimer.stop();
    m_pending.clear();
    if (!output.isEmpty()) {
        m_output.reset(limitForDisplay(output));
        renderFinalOutput();
    }
    const QString lower = output.toLower();
    QString status;
    if (success)
        status = QStringLiteral("Успех");
    else if (lower.contains(QStringLiteral("connection lost")) || lower.contains(QStringLiteral("потеря связи")))
        status = QStringLiteral("Потеря связи");
    else if (lower.contains(QStringLiteral("aborted")) || lower.contains(QStringLiteral("прервано")))
        status = QStringLiteral("Отменено");
    else
        status = QStringLiteral("Неудача");
    m_statusLabel->setText(QStringLiteral("Статус: %1").arg(status));
    // Команда завершена: ввод больше не нужен.
    setInputVisible(false);
}

void CommandResultDialog::applyWrap(bool enabled)
{
    m_text->setLineWrapMode(enabled ? QTextEdit::WidgetWidth : QTextEdit::NoWrap);
}

void CommandResultDialog::onWrapToggled(bool enabled)
{
    const QTextCursor cursor = m_text->textCursor();
    const bool atEnd = cursor.position() == cursor.anchor() &&
                       cursor.position() == m_text->document()->characterCount() - 1;
    QScrollBar *vertical = m_text->verticalScrollBar();
    const int scrollY = vertical->value();
    applyWrap(enabled);
    if (m_scroll->isChecked() && atEnd)
        moveCursorToEnd();
    else
        vertical->setValue(scrollY);
    m_wrapLines = enabled;
    ViewState().set(QStringLiteral("command_result"), QStringLiteral("wrap_lines"), enabled);
}

void CommandResultDialog::moveCursorToEnd()
{
    if (!m_scroll->isChecked())
        return;
    QTextCursor cursor = m_text->textCursor();
    cursor.movePosition(QTextCursor::End);
    m_text->setTextCursor(cursor);
    m_text->ensureCursorVisible();
}

void CommandResultDialog::setInputVisible(bool visible)
{
    m_inputContainer->setVisible(visible);
}

void CommandResultDialog::closeUpdates()
{
    // Подписки снимаются при любом закрытии, включая Escape.
    m_updatesClosed = true;
    if (m_jobs)
        disconnect(m_jobs, nullptr, this, nullptr);
}

} // namespace dno
