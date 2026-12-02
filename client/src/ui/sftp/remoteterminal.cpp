#include "ui/sftp/remoteterminal.h"

#include "ui/sftp/filepanel.h"
#include "ui/common/icons.h"

#include <QApplication>
#include <QClipboard>
#include <QFontDatabase>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QMenu>
#include <QPainter>
#include <QPointer>
#include <QRegularExpression>
#include <QScrollBar>
#include <QTextBlock>
#include <QTextCursor>
#include <QTextDocument>
#include <QToolButton>
#include <QVBoxLayout>

#include <algorithm>

namespace dno {

namespace {

const char *FlatToolButtonQss =
    "QToolButton { padding: 0; margin: 0; border: 1px solid transparent; border-radius: 4px; background: transparent; }"
    "QToolButton:hover { background: palette(midlight); border: 1px solid palette(mid); }"
    "QToolButton:pressed { background: palette(midlight); border: 1px solid palette(highlight); }"
    "QToolButton:checked { background: palette(midlight); border: 1px solid palette(highlight); }"
    "QToolButton:disabled { background: transparent; border: 1px solid transparent; }";

const QStringList FunctionKeys{
    QStringLiteral("\x1bOP"),   QStringLiteral("\x1bOQ"),   QStringLiteral("\x1bOR"),   QStringLiteral("\x1bOS"),
    QStringLiteral("\x1b[15~"), QStringLiteral("\x1b[17~"), QStringLiteral("\x1b[18~"), QStringLiteral("\x1b[19~"),
    QStringLiteral("\x1b[20~"), QStringLiteral("\x1b[21~"), QStringLiteral("\x1b[23~"), QStringLiteral("\x1b[24~"),
};

QString htmlEscape(const QString &text)
{
    QString out = text;
    out.replace(QLatin1Char('&'), QLatin1String("&amp;"));
    out.replace(QLatin1Char('<'), QLatin1String("&lt;"));
    out.replace(QLatin1Char('>'), QLatin1String("&gt;"));
    out.replace(QLatin1Char('"'), QLatin1String("&quot;"));
    return out;
}

QString cellsText(const TermRow &row, size_t count)
{
    QString text;
    for (size_t i = 0; i < count && i < row.size(); ++i) {
        const char32_t ch = row[i].ch;
        text += QString::fromUcs4(&ch, 1);
    }
    return text;
}

QString rstripped(const QString &text)
{
    int end = int(text.size());
    while (end > 0 && text[end - 1].isSpace())
        --end;
    return text.left(end);
}

// Число из параметра CSI (цифры Unicode); nullopt - не число.
std::optional<int> csiNumber(const QString &text)
{
    if (text.isEmpty())
        return 0;
    long long value = 0;
    for (const QChar c : text) {
        const int digit = c.digitValue();
        if (digit < 0 || !c.isDigit())
            return std::nullopt;
        value = value * 10 + digit;
        if (value > 1000000000)
            value = 1000000000;
    }
    return int(value);
}

QString span(const TermAttr &attr, const QString &text, const QStringList &palette)
{
    if (attr.isDefault() || text.isEmpty())
        return htmlEscape(text);
    QStringList styles;
    if (attr.flags & 1)
        styles << QStringLiteral("font-weight: bold");
    if (attr.flags & 2)
        styles << QStringLiteral("font-style: italic");
    if (attr.flags & 4)
        styles << QStringLiteral("text-decoration: underline");
    TermColor fg = attr.fg;
    TermColor bg = attr.bg;
    if (attr.flags & 8)
        std::swap(fg, bg);
    const QString fgCss = termColorCss(fg, palette);
    const QString bgCss = termColorCss(bg, palette);
    if (!fgCss.isEmpty())
        styles << QStringLiteral("color: ") + fgCss;
    if (!bgCss.isEmpty())
        styles << QStringLiteral("background-color: ") + bgCss;
    if (styles.isEmpty())
        return htmlEscape(text);
    return QStringLiteral("<span style=\"%1\">%2</span>").arg(styles.join(QStringLiteral("; ")), htmlEscape(text));
}

// shlex.split в режиме POSIX: пробелы, кавычки, обратная косая черта.
std::optional<QStringList> shlexSplit(const QString &text)
{
    QStringList tokens;
    QString token;
    bool inToken = false;
    int i = 0;
    const int n = int(text.size());
    while (i < n) {
        const QChar c = text[i];
        if (c.isSpace() && c != QChar(0x00a0)) {
            if (inToken) {
                tokens << token;
                token.clear();
                inToken = false;
            }
            ++i;
        } else if (c == QLatin1Char('\'')) {
            inToken = true;
            const int end = text.indexOf(QLatin1Char('\''), i + 1);
            if (end < 0)
                return std::nullopt;
            token += text.mid(i + 1, end - i - 1);
            i = end + 1;
        } else if (c == QLatin1Char('"')) {
            inToken = true;
            ++i;
            bool closed = false;
            while (i < n) {
                const QChar d = text[i];
                if (d == QLatin1Char('"')) {
                    closed = true;
                    ++i;
                    break;
                }
                if (d == QLatin1Char('\\')) {
                    if (i + 1 >= n)
                        return std::nullopt;
                    const QChar next = text[i + 1];
                    if (next != QLatin1Char('"') && next != QLatin1Char('\\'))
                        token += d;
                    token += next;
                    i += 2;
                    continue;
                }
                token += d;
                ++i;
            }
            if (!closed)
                return std::nullopt;
        } else if (c == QLatin1Char('\\')) {
            if (i + 1 >= n)
                return std::nullopt;
            inToken = true;
            token += text[i + 1];
            i += 2;
        } else {
            inToken = true;
            token += c;
            ++i;
        }
    }
    if (inToken)
        tokens << token;
    return tokens;
}

} // namespace

bool TermColor::operator==(const TermColor &other) const
{
    if (kind != other.kind)
        return false;
    switch (kind) {
    case None:
        return true;
    case Ansi:
    case Indexed:
        return value == other.value;
    case Rgb:
        return r == other.r && g == other.g && b == other.b;
    }
    return false;
}

QStringList ansiPalette16()
{
    return {QStringLiteral("#000000"), QStringLiteral("#aa0000"), QStringLiteral("#00aa00"), QStringLiteral("#aa5500"),
            QStringLiteral("#0000aa"), QStringLiteral("#aa00aa"), QStringLiteral("#00aaaa"), QStringLiteral("#aaaaaa"),
            QStringLiteral("#555555"), QStringLiteral("#ff5555"), QStringLiteral("#55ff55"), QStringLiteral("#ffff55"),
            QStringLiteral("#5555ff"), QStringLiteral("#ff55ff"), QStringLiteral("#55ffff"), QStringLiteral("#ffffff")};
}

QString termColorCss(const TermColor &color, const QStringList &paletteIn)
{
    const QStringList palette = paletteIn.isEmpty() ? ansiPalette16() : paletteIn;
    auto hex = [](int r, int g, int b) {
        return QStringLiteral("#%1%2%3")
            .arg(r, 2, 16, QLatin1Char('0'))
            .arg(g, 2, 16, QLatin1Char('0'))
            .arg(b, 2, 16, QLatin1Char('0'))
            .toUpper();
    };
    switch (color.kind) {
    case TermColor::None:
        return {};
    case TermColor::Ansi:
        return color.value >= 0 && color.value < 16 ? palette[color.value] : QString();
    case TermColor::Indexed: {
        // Палитра 256: 0..15 - ANSI, 16..231 - куб 6x6x6, 232..255 - оттенки серого.
        const int n = color.value;
        if (n < 16)
            return n >= 0 ? palette[n] : QString();
        if (n < 232) {
            static const int values[] = {0, 0x5F, 0x87, 0xAF, 0xD7, 0xFF};
            const int i = n - 16;
            return hex(values[i / 36], values[(i / 6) % 6], values[i % 6]);
        }
        const int v = 0x08 + (n - 232) * 10;
        return hex(v, v, v);
    }
    case TermColor::Rgb:
        return hex(color.r, color.g, color.b);
    }
    return {};
}

// --- TerminalScreen --------------------------------------------------------------------

TerminalScreen::TerminalScreen(int rowCount, int colCount) : rows(rowCount), cols(colCount), m_scrollBottom(rowCount - 1)
{
    screen.assign(size_t(rows), TermRow(size_t(cols)));
}

TermRow TerminalScreen::blankRow() const
{
    return TermRow(size_t(cols));
}

void TerminalScreen::feed(const QString &data)
{
    for (const char32_t ch : data.toUcs4())
        processChar(ch);
}

void TerminalScreen::resize(int newCols, int newRows)
{
    newCols = std::max(newCols, 1);
    newRows = std::max(newRows, 1);
    std::vector<TermRow> updated;
    for (int r = 0; r < newRows; ++r) {
        TermRow row = r < int(screen.size()) ? screen[size_t(r)] : TermRow();
        row.resize(size_t(newCols));
        updated.push_back(std::move(row));
    }
    screen = std::move(updated);
    rows = newRows;
    cols = newCols;
    cursorRow = std::min(cursorRow, rows - 1);
    cursorCol = std::min(cursorCol, cols - 1);
    m_scrollTop = 0;
    m_scrollBottom = rows - 1;
}

QString TerminalScreen::renderText() const
{
    QStringList lines;
    for (const TermRow &line : scrollback)
        lines << cellsText(line, line.size());
    for (const TermRow &row : screen)
        lines << cellsText(row, row.size());
    return lines.join(QLatin1Char('\n'));
}

QString TerminalScreen::rowText(int row) const
{
    if (row < 0 || row >= rows)
        return {};
    return rstripped(cellsText(screen[size_t(row)], screen[size_t(row)].size()));
}

QString TerminalScreen::renderHtml(const QStringList &palette) const
{
    // margin и padding убирают отступы абзацев: иначе строки выглядят двойными. Каждая
    // строка - отдельный блок документа: по номеру блока ставится курсор.
    static const QString para = QStringLiteral("<p style='margin:0; padding:0; line-height:1; white-space:pre'>");
    QString body;
    for (const TermRow &line : scrollback) {
        const QString html = line.empty() ? QString() : rowToHtml(line, palette);
        body += para + (html.isEmpty() ? QStringLiteral("&nbsp;") : html) + QStringLiteral("</p>");
    }
    for (const TermRow &row : screen) {
        const QString html = rowToHtml(row, palette);
        body += para + (html.isEmpty() ? QStringLiteral("&nbsp;") : html) + QStringLiteral("</p>");
    }
    return QStringLiteral("<html><body>") + body + QStringLiteral("</body></html>");
}

QString TerminalScreen::rowToHtml(const TermRow &row, const QStringList &palette) const
{
    if (row.empty())
        return {};
    QString parts;
    std::optional<TermAttr> current;
    QString chars;
    for (const TermCell &cell : row) {
        if (!current || !(cell.attr == *current)) {
            if (!chars.isEmpty())
                parts += span(*current, chars, palette);
            chars = QString::fromUcs4(&cell.ch, 1);
            current = cell.attr;
        } else {
            chars += QString::fromUcs4(&cell.ch, 1);
        }
    }
    if (!chars.isEmpty())
        parts += span(*current, chars, palette);
    return parts.isEmpty() ? QStringLiteral("&nbsp;") : parts;
}

TermCell TerminalScreen::blankCell() const
{
    TermCell cell;
    cell.attr = m_attr;
    return cell;
}

void TerminalScreen::putChar(char32_t ch)
{
    if (cursorCol >= cols) {
        cursorCol = 0;
        if (cursorRow == m_scrollBottom)
            scrollUp();
        else
            ++cursorRow;
    }
    screen[size_t(cursorRow)][size_t(cursorCol)] = TermCell{ch, m_attr};
    ++cursorCol;
}

void TerminalScreen::linefeed()
{
    if (cursorRow == m_scrollBottom)
        scrollUp();
    else
        ++cursorRow;
}

void TerminalScreen::scrollUp()
{
    TermRow row = screen[size_t(m_scrollTop)];
    screen.erase(screen.begin() + m_scrollTop);
    if (m_scrollTop == 0 && m_scrollBottom == rows - 1) {
        // В историю - без хвостовых пробелов.
        const QString plain = rstripped(cellsText(row, row.size()));
        TermRow trimmed;
        if (!plain.isEmpty())
            trimmed.assign(row.begin(), row.begin() + std::min<qsizetype>(plain.toUcs4().size(), qsizetype(row.size())));
        scrollback.push_back(std::move(trimmed));
        if (scrollback.size() > 2000)
            scrollback.pop_front();
    }
    screen.insert(screen.begin() + m_scrollBottom, blankRow());
}

void TerminalScreen::scrollDown()
{
    screen.erase(screen.begin() + m_scrollBottom);
    screen.insert(screen.begin() + m_scrollTop, blankRow());
}

void TerminalScreen::reverseIndex()
{
    if (cursorRow == m_scrollTop)
        scrollDown();
    else
        --cursorRow;
}

void TerminalScreen::clearScreen()
{
    screen.assign(size_t(rows), blankRow());
}

void TerminalScreen::enterAlt()
{
    if (m_altActive)
        return;
    m_savedScreen = screen;
    m_savedAltCursor = {cursorRow, cursorCol};
    m_altActive = true;
    clearScreen();
    scrollback.clear();
    cursorRow = 0;
    cursorCol = 0;
}

void TerminalScreen::exitAlt()
{
    if (!m_altActive || !m_savedScreen)
        return;
    screen = *m_savedScreen;
    cursorRow = m_savedAltCursor.first;
    cursorCol = m_savedAltCursor.second;
    m_savedScreen.reset();
    m_altActive = false;
}

void TerminalScreen::applySgr(std::vector<int> parts)
{
    TermColor fg = m_attr.fg;
    TermColor bg = m_attr.bg;
    int flags = m_attr.flags;
    // «ESC[m» без параметров - сброс, как «ESC[0m».
    if (parts.empty())
        parts.push_back(0);
    const size_t n = parts.size();
    auto extended = [&parts, n](size_t &i, TermColor &color) {
        if (i + 1 < n) {
            const int mode = parts[i + 1];
            if (mode == 5 && i + 2 < n) {
                color = TermColor{TermColor::Indexed, parts[i + 2]};
                i += 2;
            } else if (mode == 2 && i + 4 < n) {
                color = TermColor{TermColor::Rgb, 0, parts[i + 2], parts[i + 3], parts[i + 4]};
                i += 4;
            }
        }
    };
    for (size_t i = 0; i < n; ++i) {
        const int code = parts[i];
        if (code == 0) {
            fg = bg = TermColor{};
            flags = 0;
        } else if (code == 1) {
            flags |= 1;
        } else if (code == 3) {
            flags |= 2;
        } else if (code == 4) {
            flags |= 4;
        } else if (code == 7) {
            flags |= 8;
        } else if (code == 22) {
            flags &= ~1;
        } else if (code == 23) {
            flags &= ~2;
        } else if (code == 24) {
            flags &= ~4;
        } else if (code == 27) {
            flags &= ~8;
        } else if (code >= 30 && code <= 37) {
            fg = TermColor{TermColor::Ansi, code - 30};
        } else if (code == 38) {
            extended(i, fg);
        } else if (code == 39) {
            fg = TermColor{};
        } else if (code >= 40 && code <= 47) {
            bg = TermColor{TermColor::Ansi, code - 40};
        } else if (code == 48) {
            extended(i, bg);
        } else if (code == 49) {
            bg = TermColor{};
        } else if (code >= 90 && code <= 97) {
            fg = TermColor{TermColor::Ansi, code - 90 + 8};
        } else if (code >= 100 && code <= 107) {
            bg = TermColor{TermColor::Ansi, code - 100 + 8};
        }
    }
    m_attr = TermAttr{fg, bg, flags};
}

void TerminalScreen::processChar(char32_t ch)
{
    switch (m_state) {
    case State::Normal:
        if (ch == 0x1b)
            m_state = State::Esc;
        else if (ch == U'\r')
            cursorCol = 0;
        else if (ch == U'\n' || ch == 0x0b || ch == 0x0c)
            linefeed();
        else if (ch == 0x08) {
            if (cursorCol > 0)
                --cursorCol;
        } else if (ch == U'\t')
            cursorCol = std::min(((cursorCol / 8) + 1) * 8, cols - 1);
        else if (ch == 0x07)
            beepPending = true;
        else if (ch == 0)
            ;
        else
            putChar(ch);
        break;
    case State::Esc:
        if (ch == U'[') {
            m_state = State::Csi;
            m_csi.clear();
        } else if (ch == U']') {
            m_state = State::Osc;
            m_osc.clear();
        } else if (ch == U'M') {
            reverseIndex();
            m_state = State::Normal;
        } else if (ch == U'D') {
            linefeed();
            m_state = State::Normal;
        } else if (ch == U'E') {
            cursorCol = 0;
            linefeed();
            m_state = State::Normal;
        } else if (ch == U'7') {
            m_savedCursor = {cursorRow, cursorCol};
            m_state = State::Normal;
        } else if (ch == U'8') {
            cursorRow = m_savedCursor.first;
            cursorCol = m_savedCursor.second;
            m_state = State::Normal;
        } else if (ch == U'c') {
            clearScreen();
            scrollback.clear();
            cursorRow = 0;
            cursorCol = 0;
            m_attr = TermAttr{};
            m_state = State::Normal;
        } else if (ch == U'(' || ch == U')') {
            m_state = State::Charset;
        } else {
            m_state = State::Normal;
        }
        break;
    case State::Csi: {
        const QString text = QString::fromUcs4(&ch, 1);
        const QChar c = text.isEmpty() ? QChar() : text[0];
        if ((text.size() == 1 && c.isDigit()) || QStringLiteral(";?:<=>!").contains(text)) {
            m_csi += text;
        } else if ((text.size() == 1 && c.isLetter()) || text == QLatin1String("@") || text == QLatin1String("`")) {
            dispatchCsi(m_csi, c);
            m_state = State::Normal;
        } else {
            m_state = State::Normal;
        }
        break;
    }
    case State::Osc:
        if (ch == 0x07)
            m_state = State::Normal;
        else if (ch == 0x1b)
            m_state = State::OscSt;
        else
            m_osc += QString::fromUcs4(&ch, 1);
        break;
    case State::OscSt:
    case State::Charset:
        m_state = State::Normal;
        break;
    }
}

void TerminalScreen::dispatchCsi(QString buffer, QChar final)
{
    QChar privateMark;
    if (!buffer.isEmpty() && QStringLiteral("?<=>").contains(buffer[0])) {
        privateMark = buffer[0];
        buffer = buffer.mid(1);
    }
    std::vector<int> parts;
    if (!buffer.isEmpty()) {
        for (const QString &piece : buffer.split(QLatin1Char(';'))) {
            const std::optional<int> value = csiNumber(piece);
            if (!value)
                return;  // параметр не число: последовательность не применяется
            parts.push_back(*value);
        }
    }
    auto p = [&parts](size_t index, int fallback = 1) {
        return index < parts.size() && parts[index] ? parts[index] : fallback;
    };
    const char32_t f = final.unicode();
    if (f == U'A') {
        cursorRow = std::max(0, cursorRow - p(0));
    } else if (f == U'B') {
        cursorRow = std::min(rows - 1, cursorRow + p(0));
    } else if (f == U'C') {
        cursorCol = std::min(cols - 1, cursorCol + p(0));
    } else if (f == U'D') {
        cursorCol = std::max(0, cursorCol - p(0));
    } else if (f == U'H' || f == U'f') {
        cursorRow = p(0) > 0 ? std::min(p(0) - 1, rows - 1) : 0;
        cursorCol = p(1) > 0 ? std::min(p(1) - 1, cols - 1) : 0;
    } else if (f == U'G') {
        cursorCol = p(0) > 0 ? std::min(p(0) - 1, cols - 1) : 0;
    } else if (f == U'd') {
        cursorRow = p(0) > 0 ? std::min(p(0) - 1, rows - 1) : 0;
    } else if (f == U'J') {
        // Без параметра - CSI 0J: от курсора до конца экрана.
        const int n = !parts.empty() ? parts[0] : 0;
        if (n == 3) {
            scrollback.clear();
        } else if (n == 2) {
            clearScreen();
        } else if (n == 1) {
            for (int r = 0; r < cursorRow; ++r)
                clearRow(r);
            clearRowPartial(cursorRow, 0, cursorCol + 1);
        } else {
            clearRowPartial(cursorRow, cursorCol, cols);
            for (int r = cursorRow + 1; r < rows; ++r)
                clearRow(r);
        }
    } else if (f == U'K') {
        // Без параметра - CSI 0K: до конца строки.
        const int n = !parts.empty() ? parts[0] : 0;
        if (n == 2)
            clearRow(cursorRow);
        else if (n == 1)
            clearRowPartial(cursorRow, 0, cursorCol + 1);
        else
            clearRowPartial(cursorRow, cursorCol, cols);
    } else if (f == U'X') {
        const int n = p(0);
        TermRow &row = screen[size_t(cursorRow)];
        for (int i = 0; i < std::min(n, cols - cursorCol); ++i)
            row[size_t(cursorCol + i)] = blankCell();
    } else if (f == U'P') {
        const int n = std::max(0, std::min(p(0), cols - cursorCol));
        TermRow &row = screen[size_t(cursorRow)];
        row.erase(row.begin() + cursorCol, row.begin() + cursorCol + n);
        row.insert(row.end(), size_t(n), blankCell());
    } else if (f == U'@') {
        const int n = p(0);
        TermRow &row = screen[size_t(cursorRow)];
        const int at = std::min(cursorCol, int(row.size()));
        row.insert(row.begin() + at, size_t(std::min(n, cols + 1)), blankCell());
        row.resize(size_t(cols));
    } else if (f == U'L') {
        const int n = p(0);
        for (int i = 0; i < n; ++i) {
            screen.erase(screen.begin() + m_scrollBottom);
            screen.insert(screen.begin() + cursorRow, blankRow());
        }
    } else if (f == U'M') {
        const int n = p(0);
        for (int i = 0; i < n; ++i) {
            screen.erase(screen.begin() + cursorRow);
            screen.insert(screen.begin() + m_scrollBottom, blankRow());
        }
    } else if (f == U's') {
        m_savedCursor = {cursorRow, cursorCol};
    } else if (f == U'u') {
        cursorRow = m_savedCursor.first;
        cursorCol = m_savedCursor.second;
    } else if (f == U'r') {
        const int top = !parts.empty() && parts[0] ? std::max(0, parts[0] - 1) : 0;
        const int bottom = parts.size() >= 2 && parts[1] ? std::min(rows - 1, parts[1] - 1) : rows - 1;
        if (top < bottom) {
            m_scrollTop = top;
            m_scrollBottom = bottom;
        } else {
            m_scrollTop = 0;
            m_scrollBottom = rows - 1;
        }
        cursorRow = 0;
        cursorCol = 0;
    } else if (f == U'n' && !parts.empty() && parts[0] == 6) {
        response = QStringLiteral("\x1b[%1;%2R").arg(cursorRow + 1).arg(cursorCol + 1);
    } else if (f == U'm') {
        applySgr(parts);
    } else if ((f == U'h' || f == U'l') && privateMark == QLatin1Char('?')) {
        const int mode = p(0);
        if (mode == 47 || mode == 1047 || mode == 1049) {
            if (f == U'h')
                enterAlt();
            else
                exitAlt();
        }
    }
}

void TerminalScreen::clearRow(int row)
{
    screen[size_t(row)] = TermRow(size_t(cols), blankCell());
}

void TerminalScreen::clearRowPartial(int row, int start, int end)
{
    TermRow &cells = screen[size_t(row)];
    for (int c = std::max(start, 0); c < std::min(end, cols); ++c)
        cells[size_t(c)] = blankCell();
}

// --- TerminalView ------------------------------------------------------------------------

TerminalView::TerminalView(QWidget *parent) : QTextEdit(parent)
{
    m_renderTimer.setSingleShot(true);
    m_renderTimer.setInterval(40);
    connect(&m_renderTimer, &QTimer::timeout, this, &TerminalView::render);
    setReadOnly(true);
    setUndoRedoEnabled(false);
    setLineWrapMode(QTextEdit::NoWrap);
    setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    // Каретка Qt выключена: курсор-блок рисует paintEvent.
    setCursorWidth(0);
    setFocusPolicy(Qt::StrongFocus);
}

void TerminalView::changeEvent(QEvent *event)
{
    QTextEdit::changeEvent(event);
    if (event->type() == QEvent::PaletteChange || event->type() == QEvent::ApplicationPaletteChange) {
        m_lastHtml.clear();
        scheduleRender();
    }
}

QStringList TerminalView::palette16() const
{
    QStringList colors = ansiPalette16();
    // На тёмном фоне синие оттенки светлее: иначе их не прочесть.
    if (palette().color(QPalette::Base).lightness() < 128) {
        colors[4] = QStringLiteral("#6ea8fe");
        colors[12] = QStringLiteral("#9ecbff");
    }
    return colors;
}

void TerminalView::paintEvent(QPaintEvent *event)
{
    QTextEdit::paintEvent(event);
    if (!m_active)
        return;
    const QRect cr = cursorRect();
    if (cr.isNull() || cr.height() <= 0)
        return;
    const int r = m_screen.cursorRow;
    const int c = m_screen.cursorCol;
    char32_t ch = U' ';
    if (r >= 0 && r < m_screen.rows && c >= 0 && c < m_screen.cols)
        ch = m_screen.screen[size_t(r)][size_t(c)].ch;
    const int width = std::max(fontMetrics().horizontalAdvance(QLatin1Char(' ')), 1);
    const QRect block(cr.x(), cr.y(), width, cr.height());
    QPainter painter(viewport());
    painter.fillRect(block, palette().color(QPalette::Text));
    if (ch != U' ') {
        painter.setPen(palette().color(QPalette::Base));
        painter.setFont(font());
        painter.drawText(block, Qt::AlignCenter, QString::fromUcs4(&ch, 1));
    }
}

void TerminalView::start(const QString &initialCwd)
{
    if (m_active) {
        stop();
        m_pendingStart = initialCwd;
        return;
    }
    m_screen = TerminalScreen(24, 80);
    m_lastSize = {0, 0};
    m_follow = true;
    m_placedPos = -1;
    m_lastHtml.clear();
    m_shellCwd = initialCwd.isEmpty() ? QStringLiteral("/") : initialCwd;
    m_shellOldpwd = m_shellCwd;
    setPlainText(QString());
    m_active = true;
    m_terminalId = 0;
    if (m_backend.start) {
        QPointer<TerminalView> self(this);
        m_backend.start([self](bool ok, int terminalId) {
            if (!self || !self->m_active)
                return;
            if (ok && !self->m_finished.count(terminalId)) {
                self->m_terminalId = terminalId;
            } else if (!ok) {
                self->onClosed(QStringLiteral("Сессия закрыта"));
            }
        });
    }
    updateSize();
}

void TerminalView::stop()
{
    m_pendingStart.reset();
    if (m_active && m_backend.stop)
        m_backend.stop();
}

void TerminalView::clearScreen()
{
    m_screen = TerminalScreen(m_screen.rows, m_screen.cols);
    m_placedPos = -1;
    m_lastHtml.clear();
    render();
}

void TerminalView::handleOutput(int terminalId, const QString &data)
{
    // До ответа на запуск номер неизвестен: принимается любой незавершённый.
    if (!m_active || m_finished.count(terminalId) || (m_terminalId && terminalId != m_terminalId))
        return;
    m_terminalId = terminalId;
    onOutput(data);
}

void TerminalView::handleClosed(int terminalId, const QString &message)
{
    if (!m_active || m_finished.count(terminalId) || (m_terminalId && terminalId != m_terminalId))
        return;
    m_finished.insert(terminalId);
    onClosed(message);
}

void TerminalView::abort(const QString &message)
{
    if (!m_active)
        return;
    m_pendingStart.reset();
    onClosed(message);
}

void TerminalView::onOutput(const QString &data)
{
    m_screen.feed(data);
    if (m_screen.response) {
        send(*m_screen.response);
        m_screen.response.reset();
    }
    if (m_screen.beepPending) {
        m_screen.beepPending = false;
        QApplication::beep();
    }
    scheduleRender();
}

void TerminalView::onClosed(const QString &message)
{
    m_screen.feed(QStringLiteral("\n*** %1 ***\n").arg(message));
    render();
    m_active = false;
    m_terminalId = 0;
    if (m_pendingStart) {
        const QString cwd = *m_pendingStart;
        m_pendingStart.reset();
        start(cwd);
    }
}

void TerminalView::scheduleRender()
{
    if (!m_pendingRender) {
        m_pendingRender = true;
        m_renderTimer.start();
    }
}

void TerminalView::render()
{
    m_pendingRender = false;
    const QString html = m_screen.renderHtml(palette16());
    if (html != m_lastHtml) {
        m_placedPos = -1;
        m_lastHtml = html;
        setHtml(html);
    }
    placeCursor();
    if (m_follow)
        ensureCursorVisible();
}

void TerminalView::placeCursor()
{
    const int line = int(m_screen.scrollback.size()) + m_screen.cursorRow;
    QTextDocument *doc = document();
    QTextBlock block = doc->findBlockByNumber(line);
    if (!block.isValid())
        block = doc->lastBlock();
    // Колонка за концом строки (пробел после приглашения) - конец блока.
    const int blockEnd = block.position() + std::max(block.length() - 1, 0);
    const int pos = std::max(std::min(block.position() + m_screen.cursorCol, blockEnd), 0);
    if (pos == m_placedPos && pos == textCursor().position())
        return;
    m_placedPos = pos;
    QTextCursor cursor(doc);
    cursor.setPosition(pos);
    setTextCursor(cursor);
}

void TerminalView::send(const QString &text)
{
    if (m_active && m_backend.send)
        m_backend.send(text);
}

void TerminalView::sendCommand(const QString &text)
{
    send(text);
}

void TerminalView::setShellCwd(const QString &path)
{
    if (!path.isEmpty() && path != m_shellCwd) {
        m_shellOldpwd = m_shellCwd;
        m_shellCwd = path;
    }
}

void TerminalView::detectCdCommand()
{
    if (m_screen.altActive())
        return;  // альтернативный экран (vim, htop): «cd» в тексте не команда
    const QString line = m_screen.rowText(m_screen.cursorRow);
    if (line.isEmpty())
        return;
    const std::optional<QString> target = parseCd(line);
    if (target)
        emit commandEntered(*target);
}

QString TerminalView::stripPrompt(const QString &line)
{
    // Узнаваемые приглашения bash: [user@host dir]#, user@host:dir#, /path #, $ и #.
    static const QRegularExpression::PatternOptions unicode = QRegularExpression::UseUnicodePropertiesOption;
    static const QRegularExpression patterns[] = {
        QRegularExpression(QStringLiteral("^\\s*\\[[^\\]]*@[\\w.\\-]+[^\\]]*\\]\\s*[#$]\\s"), unicode),
        QRegularExpression(QStringLiteral("^\\s*[\\w.\\-]+@[\\w.\\-]+:\\S*\\s*[#$]\\s"), unicode),
        QRegularExpression(QStringLiteral("^\\s*[~/][\\w./\\-]*\\s+[$#]\\s"), unicode),
        QRegularExpression(QStringLiteral("^\\s*[$#]\\s"), unicode),
    };
    for (const QRegularExpression &pattern : patterns) {
        const QRegularExpressionMatch match = pattern.match(line);
        if (match.hasMatch())
            return line.mid(match.capturedEnd());
    }
    return line;
}

std::optional<QString> TerminalView::parseCd(const QString &input)
{
    const QString line = stripPrompt(input);
    static const QRegularExpression cdWord(QStringLiteral("(?<![\\w./~-])cd(?![\\w./~-])"),
                                           QRegularExpression::UseUnicodePropertiesOption);
    QRegularExpressionMatchIterator it = cdWord.globalMatch(line);
    int end = -1;
    while (it.hasNext())
        end = it.next().capturedEnd();
    if (end < 0)
        return std::nullopt;
    const QString rest = line.mid(end).trimmed();
    if (rest.isEmpty() || rest.startsWith(QLatin1Char(';')) || rest.startsWith(QLatin1String("&&"))
        || rest.startsWith(QLatin1Char('|')) || rest.startsWith(QLatin1Char('&')))
        return std::nullopt;  // голый cd - домашний каталог, точный путь неизвестен
    static const QRegularExpression separators(QStringLiteral("\\s*(?:;|&&|\\|\\||\\|)\\s*"),
                                               QRegularExpression::UseUnicodePropertiesOption);
    static const QRegularExpression comment(QStringLiteral("\\s+#"), QRegularExpression::UseUnicodePropertiesOption);
    QString arg = rest.split(separators).value(0);
    arg = arg.split(comment).value(0).trimmed();
    if (arg.isEmpty())
        return std::nullopt;
    if (arg == QLatin1String("-"))
        return QStringLiteral("-");
    const std::optional<QStringList> tokens = shlexSplit(arg);
    if (!tokens || tokens->size() != 1)
        return std::nullopt;  // битые кавычки или лишние аргументы: cd не сменит каталог
    const QString path = tokens->first();
    if (path.startsWith(QLatin1Char('~')))
        return std::nullopt;
    if (path == QLatin1String("/"))
        return QStringLiteral("/");
    return posixNormPath(path);
}

std::optional<QString> TerminalView::resolveCdTarget(const QString &target) const
{
    if (target == QLatin1String("/"))
        return QStringLiteral("/");
    if (target == QLatin1String("-"))
        return m_shellOldpwd.isEmpty() ? std::nullopt : std::optional<QString>(m_shellOldpwd);
    if (target.startsWith(QLatin1Char('/')))
        return target;
    const QString joined = m_shellCwd.endsWith(QLatin1Char('/')) ? m_shellCwd + target : m_shellCwd + QLatin1Char('/') + target;
    return posixNormPath(joined);
}

void TerminalView::paste()
{
    QString text = QApplication::clipboard()->text();
    if (!text.isEmpty())
        send(text.replace(QLatin1Char('\n'), QLatin1Char('\r')));
}

bool TerminalView::event(QEvent *e)
{
    // Tab и Shift+Tab Qt отдаёт смене фокуса раньше keyPressEvent: перехват здесь.
    if (e->type() == QEvent::KeyPress && m_active) {
        auto *key = static_cast<QKeyEvent *>(e);
        if (!(key->modifiers() & (Qt::ControlModifier | Qt::AltModifier))) {
            if (key->key() == Qt::Key_Tab) {
                send(QStringLiteral("\t"));
                key->accept();
                return true;
            }
            if (key->key() == Qt::Key_Backtab) {
                send(QStringLiteral("\x1b[Z"));
                key->accept();
                return true;
            }
        }
    }
    return QTextEdit::event(e);
}

void TerminalView::keyPressEvent(QKeyEvent *event)
{
    if (!m_active)
        return;
    const int key = event->key();
    const Qt::KeyboardModifiers mods = event->modifiers();
    const bool ctrl = mods & Qt::ControlModifier;
    const bool shift = mods & Qt::ShiftModifier;
    const bool alt = mods & Qt::AltModifier;
    if (ctrl && shift) {
        if (key == Qt::Key_C) {
            copy();
            return;
        }
        if (key == Qt::Key_V) {
            paste();
            return;
        }
    }
    bool handled = true;
    if (key == Qt::Key_Return || key == Qt::Key_Enter) {
        detectCdCommand();
        send(QStringLiteral("\r"));
    } else if (alt && key == Qt::Key_Backspace) {
        send(QStringLiteral("\x1b\x7f"));
    } else if (alt && key == Qt::Key_Left) {
        send(QStringLiteral("\x1b" "b"));
    } else if (alt && key == Qt::Key_Right) {
        send(QStringLiteral("\x1b" "f"));
    } else if (key == Qt::Key_Backspace) {
        send(QStringLiteral("\x7f"));
    } else if (key == Qt::Key_Tab) {
        send(QStringLiteral("\t"));
    } else if (key == Qt::Key_Escape) {
        send(QStringLiteral("\x1b"));
    } else if (key == Qt::Key_Left) {
        send(QStringLiteral("\x1b[D"));
    } else if (key == Qt::Key_Right) {
        send(QStringLiteral("\x1b[C"));
    } else if (key == Qt::Key_Up) {
        send(QStringLiteral("\x1b[A"));
    } else if (key == Qt::Key_Down) {
        send(QStringLiteral("\x1b[B"));
    } else if (key == Qt::Key_Home) {
        send(QStringLiteral("\x1b[H"));
    } else if (key == Qt::Key_End) {
        send(QStringLiteral("\x1b[F"));
    } else if (key == Qt::Key_PageUp) {
        send(QStringLiteral("\x1b[5~"));
    } else if (key == Qt::Key_PageDown) {
        send(QStringLiteral("\x1b[6~"));
    } else if (key == Qt::Key_Delete) {
        send(QStringLiteral("\x1b[3~"));
    } else if (key == Qt::Key_Insert) {
        send(QStringLiteral("\x1b[2~"));
    } else if (key >= Qt::Key_F1 && key <= Qt::Key_F12) {
        send(FunctionKeys[key - Qt::Key_F1]);
    } else if (ctrl && key >= Qt::Key_A && key <= Qt::Key_Z) {
        send(QString(QChar(key - Qt::Key_A + 1)));
    } else {
        const QString text = event->text();
        if (text.isEmpty())
            handled = false;
        else if (alt)
            send(QStringLiteral("\x1b") + text);
        else
            send(text);
    }
    if (handled)
        event->accept();
}

void TerminalView::mousePressEvent(QMouseEvent *event)
{
    QTextEdit::mousePressEvent(event);
    placeCursor();
}

void TerminalView::wheelEvent(QWheelEvent *event)
{
    QScrollBar *bar = verticalScrollBar();
    const bool atBottom = bar->value() >= bar->maximum() - 1;
    QTextEdit::wheelEvent(event);
    if (event->angleDelta().y() > 0)
        m_follow = false;
    else if (atBottom)
        m_follow = true;
}

void TerminalView::updateSize()
{
    if (!isVisible() || !m_active)
        return;
    const int charWidth = std::max(fontMetrics().horizontalAdvance(QLatin1Char(' ')), 1);
    const int lineHeight = std::max(fontMetrics().lineSpacing(), 1);
    const int cols = std::max(viewport()->width() / charWidth - 1, 10);
    const int rows = std::max(viewport()->height() / lineHeight - 1, 5);
    if (QPair<int, int>(cols, rows) != m_lastSize) {
        m_lastSize = {cols, rows};
        m_screen.resize(cols, rows);
        render();
        if (m_backend.resize)
            m_backend.resize(cols, rows);
    }
}

void TerminalView::resizeEvent(QResizeEvent *event)
{
    QTextEdit::resizeEvent(event);
    updateSize();
}

// --- RemoteTerminalWidget ----------------------------------------------------------------

RemoteTerminalWidget::RemoteTerminalWidget(QWidget *parent) : QWidget(parent)
{
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(4);
    auto *header = new QHBoxLayout;
    m_title = new QLabel(QStringLiteral("Терминал"));
    m_title->setStyleSheet(QStringLiteral("font-weight: bold;"));
    header->addWidget(m_title);
    header->addStretch(1);
    m_sync = new QToolButton(this);
    m_sync->setIcon(icons::icon(QStringLiteral("menu_sync")));
    m_sync->setToolTip(QStringLiteral("Синхронизация каталога панели и терминала"));
    m_sync->setPopupMode(QToolButton::InstantPopup);
    m_sync->setStyleSheet(QLatin1String(FlatToolButtonQss) + QLatin1String("QToolButton::menu-indicator { image: none; }"));
    auto *menu = new QMenu(m_sync);
    m_followPanel = new QAction(QStringLiteral("Панель → Терминал"), menu);
    m_followPanel->setCheckable(true);
    m_followPanel->setToolTip(QStringLiteral("Навигация по файловой панели меняет каталог в терминале"));
    m_followPanel->setChecked(true);
    m_followTerminal = new QAction(QStringLiteral("Терминал → Панель"), menu);
    m_followTerminal->setCheckable(true);
    m_followTerminal->setToolTip(QStringLiteral("Команда cd в терминале открывает каталог в файловой панели"));
    m_followTerminal->setChecked(true);
    menu->addAction(m_followPanel);
    menu->addAction(m_followTerminal);
    m_sync->setMenu(menu);
    header->addWidget(m_sync);
    layout->addLayout(header);
    m_view = new TerminalView(this);
    layout->addWidget(m_view, 1);
    connect(m_view, &TerminalView::commandEntered, this, &RemoteTerminalWidget::commandEntered);
}

void RemoteTerminalWidget::start(const QString &host, const QString &initialCwd)
{
    m_title->setText(host.isEmpty() ? QStringLiteral("Терминал") : QStringLiteral("Терминал - %1").arg(host));
    m_view->start(initialCwd);
}

void RemoteTerminalWidget::stop()
{
    m_view->stop();
}

void RemoteTerminalWidget::clear()
{
    m_view->clearScreen();
}

void RemoteTerminalWidget::sendCd(const QString &path)
{
    if (path.isEmpty())
        return;
    m_view->sendCommand(QStringLiteral(" cd %1\r").arg(shellQuote(path)));
    m_view->setShellCwd(path);
}

void RemoteTerminalWidget::updateSize()
{
    m_view->updateSize();
}

void RemoteTerminalWidget::focusTerminal()
{
    setFocus();
    m_view->setFocus();
}

void RemoteTerminalWidget::showEvent(QShowEvent *event)
{
    QWidget::showEvent(event);
    updateSize();
    m_view->setFocus();
}

QString shellQuote(const QString &text)
{
    if (text.isEmpty())
        return QStringLiteral("''");
    static const QRegularExpression unsafe(QStringLiteral("[^A-Za-z0-9_@%+=:,./-]"));
    if (!unsafe.match(text).hasMatch())
        return text;
    QString quoted = text;
    quoted.replace(QLatin1String("'"), QLatin1String("'\"'\"'"));
    return QLatin1Char('\'') + quoted + QLatin1Char('\'');
}

} // namespace dno
