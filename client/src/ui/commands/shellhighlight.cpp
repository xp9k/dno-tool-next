#include "ui/commands/shellhighlight.h"

#include <QApplication>
#include <QColor>
#include <QFont>
#include <QRegularExpression>
#include <QSet>

namespace dno {

namespace {

const QRegularExpression &wordsRe()
{
    static const QRegularExpression re(QStringLiteral("[\\w./:+-]+"), QRegularExpression::UseUnicodePropertiesOption);
    return re;
}

const QRegularExpression &variableRe()
{
    static const QRegularExpression re(QStringLiteral("\\$(?:\\{[^}]*\\}|[A-Za-z_]\\w*|[0-9]+|[@*#?$!_-])"),
                                       QRegularExpression::UseUnicodePropertiesOption);
    return re;
}

const QRegularExpression &paramRe()
{
    static const QRegularExpression re(QStringLiteral("%[\\w]+%"), QRegularExpression::UseUnicodePropertiesOption);
    return re;
}

const QRegularExpression &heredocRe()
{
    static const QRegularExpression re(
        QStringLiteral("<<(-)?\\s*(?:'([^']+)'|\"([^\"]+)\"|([\\w.-]+)|\\\\([\\w.-]+))"),
        QRegularExpression::UseUnicodePropertiesOption);
    return re;
}

const QSet<QString> &keywords()
{
    static const QSet<QString> set = [] {
        QSet<QString> out;
        for (const QString &word :
             QStringLiteral("if then else elif fi case esac for select while until do done in function time coproc")
                 .split(QLatin1Char(' ')))
            out.insert(word);
        return out;
    }();
    return set;
}

const QSet<QString> &commands()
{
    static const QSet<QString> set = [] {
        QSet<QString> out;
        const QString words = QStringLiteral(
            "echo printf read cd pwd pushd popd dirs let eval exec exit export readonly set shift "
            "source trap umask unset alias unalias bg fg jobs kill wait break continue return test "
            "true false type which grep sed awk ls cat mv cp rm mkdir chmod chown sudo apt yum dnf "
            "ssh scp find xargs tar gzip systemctl journalctl curl wget python python3 bash sh "
            "sleep touch tee cut sort head tail wc mount getent ip hostname");
        for (const QString &word : words.split(QLatin1Char(' ')))
            out.insert(word);
        return out;
    }();
    return set;
}

// Совпадение ровно с позиции pos (re.match(text, pos)).
QRegularExpressionMatch matchAt(const QRegularExpression &re, const QString &text, int pos)
{
    return re.match(text, pos, QRegularExpression::NormalMatch, QRegularExpression::AnchorAtOffsetMatchOption);
}

bool escaped(const QString &text, int pos)
{
    int start = pos;
    while (start > 0 && text.at(start - 1) == QLatin1Char('\\'))
        --start;
    return (pos - start) % 2 == 1;
}

// Совпадения в text[from:to] (finditer с границами).
void addMatches(QList<ShellSpan> &spans, const QRegularExpression &re, const QString &text, int from, int to,
                const QString &role, bool skipEscaped)
{
    const QString part = text.left(to);
    auto it = re.globalMatch(part, from);
    while (it.hasNext()) {
        const QRegularExpressionMatch m = it.next();
        if (skipEscaped && escaped(text, int(m.capturedStart())))
            continue;
        spans.append({int(m.capturedStart()), int(m.capturedEnd()), role});
    }
}

bool allDigits(const QString &word)
{
    if (word.isEmpty())
        return false;
    for (const QChar ch : word)
        if (!ch.isDigit())
            return false;
    return true;
}

} // namespace

std::pair<QList<ShellSpan>, ShellState> shellSpans(const QString &text, const ShellState &state)
{
    QString quote = state.quote;
    QList<ShellState::Heredoc> pending = state.pending;
    QList<ShellSpan> spans;
    const int n = int(text.size());
    if (!pending.isEmpty()) {
        const ShellState::Heredoc &doc = pending.first();
        QString check = text;
        if (doc.stripTabs) {
            int k = 0;
            while (k < check.size() && check.at(k) == QLatin1Char('\t'))
                ++k;
            check = check.mid(k);
        }
        if (check == doc.delimiter) {
            ShellState next;
            next.pending = pending.mid(1);
            return {{{0, n, QStringLiteral("operator")}}, next};
        }
        spans.append({0, n, QStringLiteral("string")});
        if (doc.interpolate)
            addMatches(spans, variableRe(), text, 0, n, QStringLiteral("variable"), true);
        addMatches(spans, paramRe(), text, 0, n, QStringLiteral("parameter"), false);
        ShellState next;
        next.pending = pending;
        return {spans, next};
    }

    int i = 0;
    while (i < n) {
        const int start = i;
        const QChar ch = text.at(i);
        if (!quote.isEmpty() || ch == QLatin1Char('\'') || ch == QLatin1Char('"') ||
            QStringView(text).mid(i).startsWith(QLatin1String("$'"))) {
            if (quote.isEmpty()) {
                quote = QStringView(text).mid(i).startsWith(QLatin1String("$'")) ? QStringLiteral("$'") : QString(ch);
                i += int(quote.size());
            }
            const QChar delimiter = quote == QLatin1String("$'") ? QLatin1Char('\'') : quote.at(0);
            const int contentStart = i;
            while (i < n) {
                if (text.at(i) == delimiter)
                    break;
                if (text.at(i) == QLatin1Char('\\') && (quote == QLatin1String("\"") || quote == QLatin1String("$'")))
                    i += 2;
                else
                    i += 1;
            }
            const int end = qMin(i + 1, n);
            spans.append({start, end, QStringLiteral("string")});
            const int contentEnd = qMin(i, n);
            if (quote == QLatin1String("\""))
                addMatches(spans, variableRe(), text, contentStart, contentEnd, QStringLiteral("variable"), true);
            addMatches(spans, paramRe(), text, contentStart, contentEnd, QStringLiteral("parameter"), false);
            if (i < n)
                quote.clear();
            i = end;
            continue;
        }
        if (ch == QLatin1Char('\\')) {
            i += 2;
            continue;
        }
        if (ch == QLatin1Char('#') &&
            (i == 0 || text.at(i - 1).isSpace() || QStringLiteral(";|&()").contains(text.at(i - 1)))) {
            spans.append({i, n,
                          i == 0 && text.startsWith(QLatin1String("#!")) ? QStringLiteral("shebang")
                                                                         : QStringLiteral("comment")});
            break;
        }
        QRegularExpressionMatch m = matchAt(paramRe(), text, i);
        if (!m.hasMatch())
            m = matchAt(variableRe(), text, i);
        if (m.hasMatch()) {
            spans.append({i, int(m.capturedEnd()),
                          ch == QLatin1Char('%') ? QStringLiteral("parameter") : QStringLiteral("variable")});
            i = int(m.capturedEnd());
            continue;
        }
        const QStringView rest = QStringView(text).mid(i);
        if (rest.startsWith(QLatin1String("<<")) && !rest.startsWith(QLatin1String("<<<")) &&
            (i == 0 || text.at(i - 1) != QLatin1Char('<'))) {
            m = matchAt(heredocRe(), text, i);
            if (m.hasMatch()) {
                QString delimiter = m.captured(2);
                for (int group = 3; group <= 5 && delimiter.isEmpty(); ++group)
                    delimiter = m.captured(group);
                pending.append({delimiter, !m.captured(1).isEmpty(), !m.captured(4).isEmpty()});
                spans.append({i, int(m.capturedEnd()), QStringLiteral("operator")});
                i = int(m.capturedEnd());
                continue;
            }
        }
        m = matchAt(wordsRe(), text, i);
        if (m.hasMatch()) {
            const QString word = m.captured(0);
            const int end = int(m.capturedEnd());
            QString role;
            if (keywords().contains(word))
                role = QStringLiteral("keyword");
            else if (commands().contains(word))
                role = QStringLiteral("command");
            else if (end < n && text.at(end) == QLatin1Char('='))
                role = QStringLiteral("variable");
            else if (word.startsWith(QLatin1Char('-')))
                role = QStringLiteral("option");
            else if (allDigits(word))
                role = QStringLiteral("number");
            if (!role.isEmpty())
                spans.append({i, end, role});
            i = end;
            continue;
        }
        if (QStringLiteral("|&;()<>=!{}").contains(ch))
            spans.append({i, i + 1, QStringLiteral("operator")});
        i += 1;
    }
    ShellState next;
    next.quote = quote;
    next.pending = pending;
    return {spans, next};
}

QHash<QString, QTextCharFormat> syntaxFormats(const QPalette &palette)
{
    const bool dark = palette.color(QPalette::Base).lightness() < 128;
    const QList<std::pair<const char *, const char *>> colors =
        dark ? QList<std::pair<const char *, const char *>>{{"keyword", "#82aaff"},  {"command", "#c792ea"},
                                                             {"comment", "#91a4ae"},  {"string", "#b5d68a"},
                                                             {"variable", "#f6ad82"}, {"parameter", "#80deea"},
                                                             {"operator", "#e5c07b"}, {"option", "#89c5e8"},
                                                             {"number", "#f6ad82"},   {"shebang", "#91a4ae"}}
             : QList<std::pair<const char *, const char *>>{{"keyword", "#174ea6"},  {"command", "#7b279e"},
                                                             {"comment", "#607060"},  {"string", "#27632a"},
                                                             {"variable", "#a54015"}, {"parameter", "#006978"},
                                                             {"operator", "#805600"}, {"option", "#195e82"},
                                                             {"number", "#a54015"},   {"shebang", "#607060"}};
    QHash<QString, QTextCharFormat> formats;
    for (const auto &[role, color] : colors) {
        QTextCharFormat format;
        format.setForeground(QColor(QLatin1String(color)));
        const QString name = QLatin1String(role);
        if (name == QLatin1String("keyword") || name == QLatin1String("parameter") || name == QLatin1String("shebang"))
            format.setFontWeight(QFont::Bold);
        if (name == QLatin1String("comment"))
            format.setFontItalic(true);
        formats.insert(name, format);
    }
    return formats;
}

BashSyntaxHighlighter::BashSyntaxHighlighter(QTextDocument *document) : ThemedHighlighter(document)
{
    refreshTheme(QApplication::palette());
}

void BashSyntaxHighlighter::refreshTheme(const QPalette &palette)
{
    m_formats = syntaxFormats(palette);
    rehighlight();
}

void BashSyntaxHighlighter::highlightBlock(const QString &text)
{
    const int previous = previousBlockState();
    const ShellState state = previous >= 0 && previous < int(m_states.size()) ? m_states[previous] : ShellState{};
    const auto [spans, next] = shellSpans(text, state);
    for (const ShellSpan &span : spans)
        setFormat(span.start, span.end - span.start, m_formats.value(span.role));
    int index = -1;
    for (int k = 0; k < int(m_states.size()); ++k) {
        if (m_states[k] == next) {
            index = k;
            break;
        }
    }
    if (index < 0) {
        index = int(m_states.size());
        m_states.push_back(next);
    }
    setCurrentBlockState(index);
}

} // namespace dno
