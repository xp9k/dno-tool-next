#include "ui/commands/scripteditor.h"

#include "ui/commands/codehighlight.h"
#include "ui/common/icons.h"
#include "ui/common/pending.h"
#include "ui/commands/shellhighlight.h"

#include <QAction>
#include <QActionGroup>
#include <QApplication>
#include <QCheckBox>
#include <QFontDatabase>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMenuBar>
#include <QMimeData>
#include <QPainter>
#include <QPushButton>
#include <QTextBlock>
#include <QTextDocument>
#include <QVBoxLayout>

namespace dno {

namespace {

class LineNumbers : public QWidget
{
public:
    explicit LineNumbers(ShellCodeEditor *editor) : QWidget(editor), m_editor(editor) {}
    QSize sizeHint() const override { return {m_editor->gutterWidth(), 0}; }

protected:
    void paintEvent(QPaintEvent *event) override { m_editor->paintLineNumbers(event); }

private:
    ShellCodeEditor *m_editor;
};

QString leadingWhitespace(const QString &text)
{
    int k = 0;
    while (k < text.size() && (text.at(k) == QLatin1Char(' ') || text.at(k) == QLatin1Char('\t')))
        ++k;
    return text.left(k);
}

QString lstrip(const QString &text)
{
    int k = 0;
    while (k < text.size() && text.at(k).isSpace())
        ++k;
    return text.mid(k);
}

QString rstrip(const QString &text)
{
    int k = int(text.size());
    while (k > 0 && text.at(k - 1).isSpace())
        --k;
    return text.left(k);
}

// Языки меню «Язык подсветки»; подсветка, кроме Bash и обычного текста, - этап D.
const QStringList Languages{QStringLiteral("Bash"), QStringLiteral("Python"), QStringLiteral("YAML"),
                            QStringLiteral("JSON"), QStringLiteral("PHP"), QStringLiteral("HTML"),
                            QStringLiteral("CSS"), QStringLiteral("JavaScript"), QStringLiteral("SQL"),
                            QStringLiteral("INI"), QStringLiteral("Conf"), QStringLiteral("Env"),
                            QStringLiteral("Обычный текст")};

} // namespace

QFont scriptFont()
{
    QFont font = QFontDatabase::systemFont(QFontDatabase::FixedFont);
    font.setFamilies({QStringLiteral("Cascadia Mono"), QStringLiteral("Consolas"), QStringLiteral("DejaVu Sans Mono"),
                      QStringLiteral("Liberation Mono"), font.family()});
    font.setPointSize(qMax(10, QApplication::font().pointSize()));
    return font;
}

// --- ShellCodeEditor ------------------------------------------------------------------

ShellCodeEditor::ShellCodeEditor(QWidget *parent) : QPlainTextEdit(parent)
{
    setFont(scriptFont());
    setLineWrapMode(QPlainTextEdit::NoWrap);
    setTabStopDistance(fontMetrics().horizontalAdvance(QLatin1Char(' ')) * indentWidth);
    m_gutter = new LineNumbers(this);
    m_highlighter = new BashSyntaxHighlighter(document());
    connect(this, &QPlainTextEdit::blockCountChanged, this, [this] { updateMargin(); });
    connect(this, &QPlainTextEdit::updateRequest, this, &ShellCodeEditor::updateGutter);
    connect(this, &QPlainTextEdit::cursorPositionChanged, this, &ShellCodeEditor::highlightCurrentLine);
    connect(this, &QPlainTextEdit::selectionChanged, this, &ShellCodeEditor::highlightCurrentLine);
    connect(this, &QPlainTextEdit::textChanged, this, &ShellCodeEditor::highlightCurrentLine);
    updateMargin();
    highlightCurrentLine();
}

void ShellCodeEditor::setReadOnly(bool enabled)
{
    QPlainTextEdit::setReadOnly(enabled);
    emit readOnlyChanged();
}

int ShellCodeEditor::gutterWidth() const
{
    return 16 + fontMetrics().horizontalAdvance(QLatin1Char('9')) *
                    qMax(2, int(QString::number(blockCount()).size()));
}

void ShellCodeEditor::updateMargin()
{
    setViewportMargins(gutterWidth(), 0, 0, 0);
    const QRect rect = contentsRect();
    m_gutter->setGeometry(QRect(rect.left(), rect.top(), gutterWidth(), rect.height()));
}

void ShellCodeEditor::updateGutter(const QRect &rect, int dy)
{
    if (dy)
        m_gutter->scroll(0, dy);
    else
        m_gutter->update(0, rect.y(), m_gutter->width(), rect.height());
    if (rect.contains(viewport()->rect()))
        updateMargin();
}

void ShellCodeEditor::resizeEvent(QResizeEvent *event)
{
    QPlainTextEdit::resizeEvent(event);
    updateMargin();
}

void ShellCodeEditor::changeEvent(QEvent *event)
{
    QPlainTextEdit::changeEvent(event);
    // setFont в конструкторе приходит сюда раньше, чем создана панель номеров.
    if (!m_gutter)
        return;
    if (event->type() == QEvent::PaletteChange || event->type() == QEvent::ApplicationPaletteChange) {
        if (m_highlighter)
            m_highlighter->refreshTheme(palette());
        highlightCurrentLine();
        m_gutter->update();
    }
    if (event->type() == QEvent::FontChange) {
        setTabStopDistance(fontMetrics().horizontalAdvance(QLatin1Char(' ')) * indentWidth);
        updateMargin();
    }
}

void ShellCodeEditor::paintLineNumbers(QPaintEvent *event)
{
    QPainter painter(m_gutter);
    painter.fillRect(event->rect(), palette().color(QPalette::AlternateBase));
    QTextBlock block = firstVisibleBlock();
    qreal top = blockBoundingGeometry(block).translated(contentOffset()).top();
    const int current = textCursor().blockNumber();
    while (block.isValid() && top <= event->rect().bottom()) {
        const qreal height = blockBoundingRect(block).height();
        if (block.isVisible() && top + height >= event->rect().top()) {
            painter.setPen(palette().color(block.blockNumber() == current ? QPalette::Text : QPalette::PlaceholderText));
            painter.drawText(0, qRound(top), m_gutter->width() - 8, fontMetrics().height(), Qt::AlignRight,
                             QString::number(block.blockNumber() + 1));
        }
        top += height;
        block = block.next();
    }
}

void ShellCodeEditor::highlightCurrentLine()
{
    QList<QTextEdit::ExtraSelection> selections;
    QTextEdit::ExtraSelection line;
    QColor color = palette().color(QPalette::Highlight);
    color.setAlpha(22);
    line.format.setBackground(color);
    line.format.setProperty(QTextFormat::FullWidthSelection, true);
    line.cursor = textCursor();
    line.cursor.clearSelection();
    selections.append(line);
    const QTextCursor cursor = textCursor();
    const QString word = cursor.selectedText();
    static const QRegularExpression wordRe(QStringLiteral("^\\w+$"), QRegularExpression::UseUnicodePropertiesOption);
    if (!word.isEmpty() && wordRe.match(word).hasMatch()) {
        const QRegularExpression pattern(QStringLiteral("(?<!\\w)") + QRegularExpression::escape(word) +
                                             QStringLiteral("(?!\\w)"),
                                         QRegularExpression::UseUnicodePropertiesOption);
        const auto flags = QTextDocument::FindCaseSensitively;
        QTextCursor match = document()->find(pattern, cursor.selectionStart(), flags);
        // Частично выделенный идентификатор не считается целым словом.
        if (!match.isNull() && match.selectionStart() == cursor.selectionStart()) {
            color.setAlpha(70);
            match = document()->find(pattern, 0, flags);
            while (!match.isNull()) {
                QTextEdit::ExtraSelection occurrence;
                occurrence.format.setBackground(color);
                occurrence.cursor = match;
                selections.append(occurrence);
                match = document()->find(pattern, match, flags);
            }
        }
    }
    setExtraSelections(selections);
    m_gutter->update();
}

void ShellCodeEditor::keyPressEvent(QKeyEvent *event)
{
    if (!isReadOnly() && (event->modifiers() == Qt::NoModifier || event->modifiers() == Qt::ShiftModifier)) {
        if (event->key() == Qt::Key_Tab || event->key() == Qt::Key_Backtab) {
            indent(event->key() == Qt::Key_Backtab || (event->modifiers() & Qt::ShiftModifier));
            return;
        }
        if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) {
            QTextCursor cursor = textCursor();
            const QString before = cursor.block().text().left(cursor.positionInBlock());
            cursor.beginEditBlock();
            cursor.insertText(QLatin1Char('\n') + leadingWhitespace(before));
            cursor.endEditBlock();
            setTextCursor(cursor);
            return;
        }
    }
    QPlainTextEdit::keyPressEvent(event);
}

void ShellCodeEditor::indent(bool backwards)
{
    if (isReadOnly())
        return;
    QTextCursor cursor = textCursor();
    if (!cursor.hasSelection() && !backwards) {
        cursor.insertText(useTabs ? QStringLiteral("\t")
                                  : QString(indentWidth - cursor.positionInBlock() % indentWidth, QLatin1Char(' ')));
        return;
    }
    int start = cursor.selectionStart();
    int end = cursor.selectionEnd();
    const QTextBlock first = document()->findBlock(start);
    QTextBlock last = document()->findBlock(end);
    if (end > start && end == last.position())
        last = last.previous();
    struct Change {
        int position;
        int remove;
        QString replacement;
    };
    QList<Change> changes;
    for (QTextBlock block = first; block.isValid() && block.blockNumber() <= last.blockNumber(); block = block.next()) {
        const QString text = block.text();
        int remove = 0;
        if (backwards) {
            if (text.startsWith(QLatin1Char('\t'))) {
                remove = 1;
            } else {
                int spaces = 0;
                while (spaces < text.size() && text.at(spaces) == QLatin1Char(' '))
                    ++spaces;
                remove = qMin(indentWidth, spaces);
            }
        }
        changes.append({block.position(), remove,
                        backwards ? QString() : (useTabs ? QStringLiteral("\t") : QString(indentWidth, QLatin1Char(' ')))});
    }
    cursor.beginEditBlock();
    for (auto it = changes.crbegin(); it != changes.crend(); ++it) {
        cursor.setPosition(it->position);
        cursor.setPosition(it->position + it->remove, QTextCursor::KeepAnchor);
        cursor.insertText(it->replacement);
    }
    cursor.endEditBlock();
    if (end > start) {
        const Change &firstChange = changes.first();
        start = qMax(first.position(), start + int(firstChange.replacement.size()) -
                                           qMin(firstChange.remove, start - first.position()));
        for (const Change &change : std::as_const(changes))
            end += int(change.replacement.size()) - change.remove;
        cursor.setPosition(start);
        cursor.setPosition(qMax(start, end), QTextCursor::KeepAnchor);
    } else {
        const Change &change = changes.first();
        cursor.setPosition(qMax(change.position, start + int(change.replacement.size()) -
                                                     qMin(change.remove, start - change.position)));
    }
    setTextCursor(cursor);
}

void ShellCodeEditor::setLanguage(const QString &language)
{
    if (m_highlighter) {
        m_highlighter->setDocument(nullptr);
        m_highlighter->deleteLater();
        m_highlighter = nullptr;
    }
    m_language = language;
    if (language == QLatin1String("Bash")) {
        m_highlighter = new BashSyntaxHighlighter(document());
        m_highlighter->refreshTheme(palette());
    } else if (CoreSyntaxHighlighter::languages().contains(language) && CoreSyntaxHighlighter::connection()) {
        // Разметка остальных языков - в ядре (лексеры pygments).
        m_highlighter = new CoreSyntaxHighlighter(document(), language);
        m_highlighter->refreshTheme(palette());
    }
}

ThemedHighlighter *ShellCodeEditor::highlighter() const
{
    return m_highlighter;
}

void ShellCodeEditor::wheelEvent(QWheelEvent *event)
{
    if (event->modifiers() & Qt::ControlModifier) {
        zoomIn(event->angleDelta().y() > 0 ? 1 : -1);
        event->accept();
    } else {
        QPlainTextEdit::wheelEvent(event);
    }
}

void ShellCodeEditor::insertFromMimeData(const QMimeData *source)
{
    if (!isReadOnly())
        insertPlainText(source->text());
}

void ShellCodeEditor::lineAction(const QString &operation)
{
    if (isReadOnly())
        return;
    const QTextCursor cursor = textCursor();
    const QTextBlock first = document()->findBlock(cursor.selectionStart());
    QTextBlock last = document()->findBlock(cursor.selectionEnd());
    if (cursor.hasSelection() && cursor.selectionEnd() == last.position())
        last = last.previous();
    int start = first.position();
    int end = last.position() + last.length() - 1;
    QTextCursor edit(document());
    edit.setPosition(start);
    edit.setPosition(end, QTextCursor::KeepAnchor);
    const QString text = edit.selectedText().replace(QChar(0x2029), QLatin1Char('\n'));
    if (operation == QLatin1String("duplicate")) {
        edit.beginEditBlock();
        edit.setPosition(end);
        edit.insertText(QLatin1Char('\n') + text);
        edit.endEditBlock();
    } else if (operation == QLatin1String("delete")) {
        edit.beginEditBlock();
        if (last.next().isValid()) {
            edit.setPosition(end + 1, QTextCursor::KeepAnchor);
        } else if (start) {
            edit.setPosition(start - 1);
            edit.setPosition(end, QTextCursor::KeepAnchor);
        }
        edit.insertText(QString());
        edit.endEditBlock();
    } else if (operation == QLatin1String("up") || operation == QLatin1String("down")) {
        const bool up = operation == QLatin1String("up");
        const QTextBlock neighbor = up ? first.previous() : last.next();
        if (!neighbor.isValid())
            return;
        QString replacement;
        if (up) {
            edit.setPosition(neighbor.position());
            edit.setPosition(end, QTextCursor::KeepAnchor);
            replacement = text + QLatin1Char('\n') + neighbor.text();
            start = neighbor.position();
        } else {
            edit.setPosition(start);
            edit.setPosition(neighbor.position() + neighbor.length() - 1, QTextCursor::KeepAnchor);
            replacement = neighbor.text() + QLatin1Char('\n') + text;
            start += int(neighbor.text().size()) + 1;
        }
        edit.beginEditBlock();
        edit.insertText(replacement);
        edit.endEditBlock();
        edit.setPosition(start);
        edit.setPosition(start + int(text.size()), QTextCursor::KeepAnchor);
    } else if (operation == QLatin1String("comment")) {
        static const QHash<QString, QString> markers{
            {QStringLiteral("Bash"), QStringLiteral("#")},       {QStringLiteral("Python"), QStringLiteral("#")},
            {QStringLiteral("YAML"), QStringLiteral("#")},       {QStringLiteral("INI"), QStringLiteral(";")},
            {QStringLiteral("Conf"), QStringLiteral("#")},       {QStringLiteral("Env"), QStringLiteral("#")},
            {QStringLiteral("PHP"), QStringLiteral("//")},       {QStringLiteral("JavaScript"), QStringLiteral("//")},
            {QStringLiteral("SQL"), QStringLiteral("--")},       {QStringLiteral("HTML"), QStringLiteral("<!--")},
            {QStringLiteral("CSS"), QStringLiteral("/*")}};
        if (!markers.contains(m_language))
            return;
        const QString marker = markers.value(m_language);
        const QString closing = m_language == QLatin1String("HTML")  ? QStringLiteral(" -->")
                                : m_language == QLatin1String("CSS") ? QStringLiteral(" */")
                                                                     : QString();
        const QStringList lines = text.split(QLatin1Char('\n'));
        bool uncomment = true;
        for (const QString &line : lines) {
            if (line.trimmed().isEmpty())
                continue;
            if (!(lstrip(line).startsWith(marker) && (closing.isEmpty() || rstrip(line).endsWith(closing.trimmed())))) {
                uncomment = false;
                break;
            }
        }
        QStringList result;
        for (const QString &line : lines) {
            const QString indentText = line.left(line.size() - lstrip(line).size());
            QString body = line.mid(indentText.size());
            if (!body.isEmpty()) {
                if (uncomment) {
                    body = body.mid(marker.size());
                    if (body.startsWith(QLatin1Char(' ')))
                        body = body.mid(1);
                    if (!closing.isEmpty()) {
                        body = rstrip(body);
                        body = rstrip(body.left(body.size() - closing.trimmed().size()));
                    }
                } else {
                    body = marker + QLatin1Char(' ') + body + closing;
                }
            }
            result.append(indentText + body);
        }
        edit.beginEditBlock();
        edit.insertText(result.join(QLatin1Char('\n')));
        edit.endEditBlock();
        end = edit.position();
        edit.setPosition(start);
        edit.setPosition(end, QTextCursor::KeepAnchor);
    }
    setTextCursor(edit);
}

// --- ScriptEditor ---------------------------------------------------------------------

ScriptEditor::ScriptEditor(QWidget *parent, bool readOnly, bool showMenu) : QWidget(parent)
{
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    m_menuBar = new QMenuBar(this);
    m_menuBar->setNativeMenuBar(false);
    layout->setMenuBar(m_menuBar);
    m_menuBar->setVisible(showMenu);
    m_actionsMenu = m_menuBar->addMenu(QStringLiteral("✏️ Правка"));
    m_searchMenu = m_menuBar->addMenu(QStringLiteral("🔎 Поиск"));
    m_viewMenu = m_menuBar->addMenu(QStringLiteral("👁️ Вид"));
    m_settingsMenu = m_menuBar->addMenu(QStringLiteral("⚙️ Настройки"));
    m_wrap = m_viewMenu->addAction(QStringLiteral("Перенос строк"));
    m_wrap->setCheckable(true);
    m_whitespace = m_viewMenu->addAction(QStringLiteral("Показывать пробелы и табуляцию"));
    m_whitespace->setCheckable(true);

    m_searchPanel = new QWidget;
    auto *searchLayout = new QVBoxLayout(m_searchPanel);
    searchLayout->setContentsMargins(0, 0, 0, 0);
    auto *searchRow = new QHBoxLayout;
    m_search = new QLineEdit;
    m_search->setPlaceholderText(QStringLiteral("Поиск (Ctrl+F)"));
    m_search->setClearButtonEnabled(true);
    searchRow->addWidget(m_search, 1);
    m_case = new QCheckBox(QStringLiteral("Aa"));
    m_case->setToolTip(QStringLiteral("Учитывать регистр"));
    m_whole = new QCheckBox(QStringLiteral("Слово"));
    m_regex = new QCheckBox(QStringLiteral("Regex"));
    for (QCheckBox *control : {m_case, m_whole, m_regex})
        searchRow->addWidget(control);
    for (const auto &[label, back] : {std::pair{"↑", true}, std::pair{"↓", false}}) {
        auto *button = new QPushButton(QString::fromUtf8(label));
        button->setAutoDefault(false);
        button->setMaximumWidth(28);
        const bool backwards = back;
        connect(button, &QPushButton::clicked, this, [this, backwards] { find(backwards); });
        searchRow->addWidget(button);
    }
    searchLayout->addLayout(searchRow);
    m_replacePanel = new QWidget;
    auto *replaceRow = new QHBoxLayout(m_replacePanel);
    replaceRow->setContentsMargins(0, 0, 0, 0);
    m_replacement = new QLineEdit;
    m_replacement->setPlaceholderText(QStringLiteral("Замена (группы regex: \\1, \\g<имя>)"));
    replaceRow->addWidget(m_replacement, 1);
    for (const auto &[label, all] : {std::pair{"Заменить", false}, std::pair{"Заменить всё", true}}) {
        auto *button = new QPushButton(QString::fromUtf8(label));
        button->setAutoDefault(false);
        const bool replaceEverything = all;
        connect(button, &QPushButton::clicked, this, [this, replaceEverything] {
            if (replaceEverything)
                replaceAll();
            else
                replaceOne();
        });
        replaceRow->addWidget(button);
        m_replaceButtons.append(button);
    }
    searchLayout->addWidget(m_replacePanel);
    m_searchError = new QLabel;
    m_searchError->setWordWrap(true);
    searchLayout->addWidget(m_searchError);
    layout->addWidget(m_searchPanel);
    m_searchPanel->hide();
    m_replacePanel->hide();
    m_editor = new ShellCodeEditor(this);
    layout->addWidget(m_editor, 1);
    m_status = new QLabel;
    m_status->setWordWrap(true);
    layout->addWidget(m_status);

    addEditorAction(QStringLiteral("Найти…"), QStringLiteral("Ctrl+F"), [this] { focusSearch(); }, false, m_searchMenu);
    // Замена изменяет текст: в режиме только чтения пункт и Ctrl+H выключены.
    m_replaceAction = addEditorAction(QStringLiteral("Заменить…"), QStringLiteral("Ctrl+H"), [this] { focusSearch(true); },
                                      true, m_searchMenu);
    m_searchMenu->addSeparator();
    addEditorAction(QStringLiteral("Следующее совпадение"), QStringLiteral("F3"), [this] { find(); }, false, m_searchMenu);
    addEditorAction(QStringLiteral("Предыдущее совпадение"), QStringLiteral("Shift+F3"), [this] { find(true); }, false,
                    m_searchMenu);
    m_searchMenu->addSeparator();
    addEditorAction(QStringLiteral("Перейти к строке…"), QStringLiteral("Ctrl+G"), [this] { gotoLine(); }, false,
                    m_searchMenu);
    m_undo = addEditorAction(QStringLiteral("Отменить"), QStringLiteral("Ctrl+Z"), [this] { m_editor->undo(); }, true);
    m_redo = addEditorAction(QStringLiteral("Повторить"), QStringLiteral("Ctrl+Y"), [this] { m_editor->redo(); }, true);
    m_actionsMenu->addSeparator();
    addEditorAction(QStringLiteral("Вырезать"), QStringLiteral("Ctrl+X"), [this] { m_editor->cut(); }, true);
    addEditorAction(QStringLiteral("Копировать"), QStringLiteral("Ctrl+C"), [this] { m_editor->copy(); });
    addEditorAction(QStringLiteral("Вставить"), QStringLiteral("Ctrl+V"), [this] { m_editor->paste(); }, true);
    addEditorAction(QStringLiteral("Выделить всё"), QStringLiteral("Ctrl+A"), [this] { m_editor->selectAll(); });
    m_actionsMenu->addSeparator();
    const QList<std::tuple<QString, QString, QString>> lineActions{
        {QStringLiteral("Дублировать строки"), QStringLiteral("Ctrl+D"), QStringLiteral("duplicate")},
        {QStringLiteral("Удалить строки"), QStringLiteral("Ctrl+Shift+K"), QStringLiteral("delete")},
        {QStringLiteral("Переместить вверх"), QStringLiteral("Alt+Up"), QStringLiteral("up")},
        {QStringLiteral("Переместить вниз"), QStringLiteral("Alt+Down"), QStringLiteral("down")},
        {QStringLiteral("Комментарий"), QStringLiteral("Ctrl+/"), QStringLiteral("comment")}};
    for (const auto &[label, key, op] : lineActions) {
        const QString operation = op;
        addEditorAction(label, key, [this, operation] { m_editor->lineAction(operation); }, true);
    }
    addEditorAction(QStringLiteral("Увеличить отступ"), QString(), [this] { m_editor->indent(false); }, true);
    addEditorAction(QStringLiteral("Уменьшить отступ"), QString(), [this] { m_editor->indent(true); }, true);
    m_viewMenu->addSeparator();
    addEditorAction(QStringLiteral("Увеличить масштаб"), QStringLiteral("Ctrl++"), [this] { m_editor->zoomIn(1); },
                    false, m_viewMenu);
    addEditorAction(QStringLiteral("Уменьшить масштаб"), QStringLiteral("Ctrl+-"), [this] { m_editor->zoomOut(1); },
                    false, m_viewMenu);
    m_save = addEditorAction(QStringLiteral("Сохранить"), QStringLiteral("Ctrl+S"), [this] { emit saveRequested(); },
                             true, nullptr, false);
    m_save->setEnabled(false);
    connect(m_wrap, &QAction::toggled, this, [this](bool enabled) {
        m_editor->setLineWrapMode(enabled ? QPlainTextEdit::WidgetWidth : QPlainTextEdit::NoWrap);
    });
    connect(m_whitespace, &QAction::toggled, this, &ScriptEditor::showWhitespace);

    QMenu *languageMenu = m_settingsMenu->addMenu(QStringLiteral("Язык подсветки"));
    languageMenu->setIcon(icons::icon(QStringLiteral("command")));
    languageMenu->menuAction()->setProperty("dnoIconKey", QStringLiteral("command"));
    languageMenu->setToolTipsVisible(true);
    m_languageGroup = new QActionGroup(this);
    for (const QString &language : Languages) {
        QAction *action = languageMenu->addAction(language);
        action->setCheckable(true);
        m_languageGroup->addAction(action);
        action->setChecked(language == QLatin1String("Bash"));
        connect(action, &QAction::triggered, this, [this, language] { setLanguage(language); });
        m_languageActions.insert(language, action);
        // Подсветка других языков переносится вместе с редактором файлов SFTP.
        if (language != QLatin1String("Bash") && language != QStringLiteral("Обычный текст"))
            markPending(action, "D");
    }
    QMenu *indentationMenu = m_settingsMenu->addMenu(QStringLiteral("Отступы"));
    indentationMenu->setIcon(icons::icon(QStringLiteral("menu_settings")));
    indentationMenu->menuAction()->setProperty("dnoIconKey", QStringLiteral("menu_settings"));
    auto *indentationGroup = new QActionGroup(this);
    const QStringList indentLabels{QStringLiteral("2 пробела"), QStringLiteral("4 пробела"),
                                   QStringLiteral("8 пробелов"), QStringLiteral("Табуляция")};
    for (int index = 0; index < indentLabels.size(); ++index) {
        QAction *action = indentationMenu->addAction(indentLabels.at(index));
        action->setCheckable(true);
        indentationGroup->addAction(action);
        action->setChecked(index == 1);
        connect(action, &QAction::triggered, this, [this, index] { indentationChanged(index); });
        m_indentationActions.append(action);
    }

    connect(m_search, &QLineEdit::textChanged, this, [this] { searchChanged(); });
    for (QCheckBox *control : {m_case, m_whole, m_regex})
        connect(control, &QCheckBox::toggled, this, [this] { searchChanged(); });
    connect(m_editor, &QPlainTextEdit::cursorPositionChanged, this, &ScriptEditor::updateStatus);
    connect(m_editor, &QPlainTextEdit::selectionChanged, this, &ScriptEditor::updateStatus);
    connect(m_editor, &QPlainTextEdit::textChanged, this, &ScriptEditor::updateStatus);
    connect(m_editor, &ShellCodeEditor::readOnlyChanged, this, &ScriptEditor::updateActions);
    connect(m_editor, &QPlainTextEdit::undoAvailable, this, &ScriptEditor::updateActions);
    connect(m_editor, &QPlainTextEdit::redoAvailable, this, &ScriptEditor::updateActions);
    for (QWidget *control : {static_cast<QWidget *>(m_editor), static_cast<QWidget *>(m_search),
                             static_cast<QWidget *>(m_replacement)})
        control->installEventFilter(this);
    setReadOnly(readOnly);
    updateStatus();
}

QAction *ScriptEditor::addEditorAction(const QString &label, const QString &shortcut, const std::function<void()> &callback,
                                       bool mutating, QMenu *menu, bool inMenu)
{
    auto *action = new QAction(label, this);
    static const QHash<QString, QString> iconKeys{
        {QStringLiteral("Ctrl+Z"), QStringLiteral("ve_undo")},          {QStringLiteral("Ctrl+Y"), QStringLiteral("ve_redo")},
        {QStringLiteral("Ctrl+C"), QStringLiteral("menu_copy_name")},   {QStringLiteral("Ctrl+F"), QStringLiteral("menu_scanner")},
        {QStringLiteral("Ctrl+G"), QStringLiteral("menu_forward")},     {QStringLiteral("Ctrl+S"), QStringLiteral("menu_save")},
        {QStringLiteral("Ctrl+D"), QStringLiteral("menu_copy_name")},   {QStringLiteral("Ctrl+Shift+K"), QStringLiteral("menu_delete")},
        {QStringLiteral("Alt+Up"), QStringLiteral("menu_up")},          {QStringLiteral("Alt+Down"), QStringLiteral("menu_down")}};
    const QString iconKey = iconKeys.value(shortcut);
    if (!iconKey.isEmpty()) {
        action->setIcon(icons::icon(iconKey));
        action->setProperty("dnoIconKey", iconKey);
    }
    action->setShortcut(QKeySequence(shortcut));
    action->setShortcutContext(Qt::WidgetWithChildrenShortcut);
    connect(action, &QAction::triggered, this, [callback] { callback(); });
    static const QStringList editorKeys{QStringLiteral("Ctrl+Z"), QStringLiteral("Ctrl+Y"), QStringLiteral("Ctrl+X"),
                                        QStringLiteral("Ctrl+C"), QStringLiteral("Ctrl+V"), QStringLiteral("Ctrl+A")};
    if (editorKeys.contains(shortcut)) {
        action->setShortcutContext(Qt::WidgetShortcut);
        m_editor->addAction(action);
    } else {
        addAction(action);
    }
    if (inMenu)
        (menu ? menu : m_actionsMenu)->addAction(action);
    if (mutating)
        m_mutating.append(action);
    return action;
}

void ScriptEditor::attachMenuBar(QMenuBar *menuBar)
{
    for (QAction *action : m_menuBar->actions())
        menuBar->addAction(action);
    m_menuBar->hide();
}

void ScriptEditor::setSaveEnabled(bool enabled)
{
    m_saveEnabled = enabled;
    updateActions();
}

void ScriptEditor::setReadOnly(bool enabled)
{
    m_editor->setReadOnly(enabled);
    updateActions();
}

void ScriptEditor::updateActions()
{
    const bool writable = !m_editor->isReadOnly();
    for (QAction *action : std::as_const(m_mutating))
        action->setEnabled(writable);
    m_undo->setEnabled(writable && m_editor->document()->isUndoAvailable());
    m_redo->setEnabled(writable && m_editor->document()->isRedoAvailable());
    m_save->setEnabled(writable && m_saveEnabled);
    for (QPushButton *button : std::as_const(m_replaceButtons))
        button->setEnabled(writable);
    m_replacement->setReadOnly(!writable);
}

void ScriptEditor::indentationChanged(int index)
{
    m_indentationActions.at(index)->setChecked(true);
    m_editor->useTabs = index == 3;
    m_editor->indentWidth = QList<int>{2, 4, 8, 4}.at(index);
    m_editor->setTabStopDistance(m_editor->fontMetrics().horizontalAdvance(QLatin1Char(' ')) * m_editor->indentWidth);
}

void ScriptEditor::setLanguage(const QString &language)
{
    if (!m_languageActions.contains(language))
        return;
    m_languageActions.value(language)->setChecked(true);
    m_editor->setLanguage(language);
    updateStatus();
}

void ScriptEditor::showWhitespace(bool enabled)
{
    QTextOption option = m_editor->document()->defaultTextOption();
    QTextOption::Flags flags = option.flags();
    flags.setFlag(QTextOption::ShowTabsAndSpaces, enabled);
    option.setFlags(flags);
    m_editor->document()->setDefaultTextOption(option);
}

bool ScriptEditor::eventFilter(QObject *watched, QEvent *event)
{
    if (event->type() == QEvent::KeyPress) {
        auto *key = static_cast<QKeyEvent *>(event);
        if (key->key() == Qt::Key_Escape && m_searchPanel->isVisible()) {
            m_searchPanel->hide();
            m_editor->setFocus();
            return true;
        }
        const bool enter = key->key() == Qt::Key_Return || key->key() == Qt::Key_Enter;
        if (watched == m_search && enter) {
            find(key->modifiers() & Qt::ShiftModifier);
            return true;
        }
        if (watched == m_replacement && enter) {
            replaceOne();
            return true;
        }
    }
    return QWidget::eventFilter(watched, event);
}

void ScriptEditor::keyPressEvent(QKeyEvent *event)
{
    if (event->key() == Qt::Key_Escape && m_searchPanel->isVisible()) {
        m_searchPanel->hide();
        m_editor->setFocus();
        event->accept();
    } else {
        QWidget::keyPressEvent(event);
    }
}

void ScriptEditor::focusSearch(bool replace)
{
    m_searchPanel->show();
    m_replacePanel->setVisible(replace);
    m_search->setFocus();
    m_search->selectAll();
}

void ScriptEditor::searchChanged()
{
    m_lastMatch.reset();
    m_searchError->clear();
    if (!m_search->text().isEmpty())
        find(false, true);
}

std::optional<QRegularExpression> ScriptEditor::pattern()
{
    const QString query = m_search->text();
    if (query.isEmpty())
        return std::nullopt;
    QString source = m_regex->isChecked() ? query : QRegularExpression::escape(query);
    if (m_whole->isChecked())
        source = QStringLiteral("(?<!\\w)(?:") + source + QStringLiteral(")(?!\\w)");
    QRegularExpression::PatternOptions options = QRegularExpression::UseUnicodePropertiesOption;
    if (!m_case->isChecked())
        options |= QRegularExpression::CaseInsensitiveOption;
    QRegularExpression re(source, options);
    if (!re.isValid()) {
        m_searchError->setText(QStringLiteral("Ошибка regex: %1").arg(re.errorString()));
        return std::nullopt;
    }
    m_searchError->clear();
    return re;
}

std::optional<QString> ScriptEditor::expand(const QRegularExpressionMatch &match, const QString &templ)
{
    QString out;
    for (int i = 0; i < templ.size(); ++i) {
        const QChar ch = templ.at(i);
        if (ch != QLatin1Char('\\') || i + 1 >= templ.size()) {
            out += ch;
            continue;
        }
        const QChar next = templ.at(++i);
        if (next.isDigit()) {
            QString digits(next);
            if (i + 1 < templ.size() && templ.at(i + 1).isDigit())
                digits += templ.at(++i);
            const int group = digits.toInt();
            if (group > match.lastCapturedIndex()) {
                m_searchError->setText(QStringLiteral("Ошибка замены: invalid group reference %1").arg(group));
                return std::nullopt;
            }
            out += match.captured(group);
        } else if (next == QLatin1Char('g') && i + 1 < templ.size() && templ.at(i + 1) == QLatin1Char('<')) {
            const int close = int(templ.indexOf(QLatin1Char('>'), i + 2));
            if (close < 0) {
                m_searchError->setText(QStringLiteral("Ошибка замены: missing >, unterminated name"));
                return std::nullopt;
            }
            const QString name = templ.mid(i + 2, close - i - 2);
            bool numeric = false;
            const int number = name.toInt(&numeric);
            if (numeric ? number > match.lastCapturedIndex() : !match.regularExpression().namedCaptureGroups().contains(name)) {
                m_searchError->setText(QStringLiteral("Ошибка замены: unknown group name '%1'").arg(name));
                return std::nullopt;
            }
            out += numeric ? match.captured(number) : match.captured(name);
            i = close;
        } else if (next == QLatin1Char('n')) {
            out += QLatin1Char('\n');
        } else if (next == QLatin1Char('t')) {
            out += QLatin1Char('\t');
        } else if (next == QLatin1Char('r')) {
            out += QLatin1Char('\r');
        } else if (next == QLatin1Char('\\')) {
            out += QLatin1Char('\\');
        } else if (next.isLetter() && next.unicode() < 128) {
            m_searchError->setText(QStringLiteral("Ошибка замены: bad escape \\%1").arg(next));
            return std::nullopt;
        } else {
            out += QLatin1Char('\\');
            out += next;
        }
    }
    return out;
}

void ScriptEditor::find(bool backwards, bool fromStart)
{
    const std::optional<QRegularExpression> re = pattern();
    if (!re) {
        if (m_search->text().isEmpty())
            focusSearch();
        return;
    }
    const QString text = m_editor->toPlainText();
    QTextCursor cursor = m_editor->textCursor();
    const int position = backwards ? cursor.selectionStart() : cursor.selectionEnd();
    std::optional<std::pair<int, int>> chosen, fallback;
    auto it = re->globalMatch(text);
    if (backwards) {
        while (it.hasNext()) {
            const QRegularExpressionMatch m = it.next();
            const std::pair<int, int> span{int(m.capturedStart()), int(m.capturedEnd())};
            fallback = span;
            if (fromStart || span.second <= position) {
                if (!(m_lastMatch == span && span.first == span.second && span.first == position))
                    chosen = span;
            }
        }
    } else {
        while (it.hasNext()) {
            const QRegularExpressionMatch m = it.next();
            const std::pair<int, int> span{int(m.capturedStart()), int(m.capturedEnd())};
            if (!fallback)
                fallback = span;
            if (fromStart || span.first >= position) {
                if (m_lastMatch == span && span.first == span.second && span.first == position && !fromStart)
                    continue;
                chosen = span;
                break;
            }
        }
    }
    if (!chosen)
        chosen = fallback;
    if (!chosen) {
        m_searchError->setText(QStringLiteral("Совпадений нет"));
        m_lastMatch.reset();
        return;
    }
    m_lastMatch = chosen;
    cursor.setPosition(chosen->first);
    cursor.setPosition(chosen->second, QTextCursor::KeepAnchor);
    m_editor->setTextCursor(cursor);
    m_editor->ensureCursorVisible();
}

void ScriptEditor::replaceOne()
{
    if (m_editor->isReadOnly())
        return;
    const std::optional<QRegularExpression> re = pattern();
    if (!re)
        return;
    const QString text = m_editor->toPlainText();
    QTextCursor cursor = m_editor->textCursor();
    const int start = cursor.selectionStart();
    const int end = cursor.selectionEnd();
    const QRegularExpressionMatch match =
        re->match(text, start, QRegularExpression::NormalMatch, QRegularExpression::AnchorAtOffsetMatchOption);
    if (!match.hasMatch() || match.capturedEnd() != end ||
        (start == end && m_lastMatch != std::pair<int, int>{start, end})) {
        find();
        return;
    }
    QString replacement = m_replacement->text();
    if (m_regex->isChecked()) {
        const std::optional<QString> expanded = expand(match, replacement);
        if (!expanded)
            return;
        replacement = *expanded;
    }
    cursor.insertText(replacement);
    m_editor->setTextCursor(cursor);
    if (start == end)
        m_lastMatch = std::pair<int, int>{start + int(replacement.size()), start + int(replacement.size())};
    else
        m_lastMatch.reset();
    find();
}

void ScriptEditor::replaceAll()
{
    if (m_editor->isReadOnly())
        return;
    const std::optional<QRegularExpression> re = pattern();
    if (!re)
        return;
    const QString text = m_editor->toPlainText();
    struct Change {
        int start;
        int end;
        QString replacement;
    };
    QList<Change> changes;
    auto it = re->globalMatch(text);
    while (it.hasNext()) {
        const QRegularExpressionMatch m = it.next();
        QString replacement = m_replacement->text();
        if (m_regex->isChecked()) {
            const std::optional<QString> expanded = expand(m, replacement);
            if (!expanded)
                return;
            replacement = *expanded;
        }
        changes.append({int(m.capturedStart()), int(m.capturedEnd()), replacement});
    }
    QTextCursor cursor = m_editor->textCursor();
    cursor.beginEditBlock();
    for (auto change = changes.crbegin(); change != changes.crend(); ++change) {
        cursor.setPosition(change->start);
        cursor.setPosition(change->end, QTextCursor::KeepAnchor);
        cursor.insertText(change->replacement);
    }
    cursor.endEditBlock();
    m_lastMatch.reset();
    m_searchError->setText(QStringLiteral("Заменено: %1").arg(changes.size()));
}

void ScriptEditor::gotoLine()
{
    bool ok = false;
    const int line = QInputDialog::getInt(this, QStringLiteral("Переход к строке"), QStringLiteral("Номер строки:"),
                                          m_editor->textCursor().blockNumber() + 1, 1, m_editor->blockCount(), 1, &ok);
    if (ok) {
        m_editor->setTextCursor(QTextCursor(m_editor->document()->findBlockByNumber(line - 1)));
        m_editor->setFocus();
    }
}

void ScriptEditor::updateStatus()
{
    const QTextCursor cursor = m_editor->textCursor();
    m_status->setText(QStringLiteral("Строка %1, столбец %2  ·  Выделено: %3  ·  Строк: %4  ·  %5")
                          .arg(cursor.blockNumber() + 1)
                          .arg(cursor.positionInBlock() + 1)
                          .arg(cursor.selectedText().size())
                          .arg(m_editor->blockCount())
                          .arg(m_editor->language()));
}

} // namespace dno
