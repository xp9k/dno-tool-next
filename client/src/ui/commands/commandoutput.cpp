#include "ui/commands/commandoutput.h"

#include <QRegularExpression>

namespace dno {

namespace {

// Удаление середины выполняется пакетами, а не на каждую новую строку.
constexpr int RetainSlackLines = 1024;

QString outputMarker(qsizetype count)
{
    return QStringLiteral("\n[… пропущено %1 символов вывода …]\n").arg(count);
}

bool hasNonPlain(const QString &text)
{
    // [\x00-\x08\x0b-\x1f\x7f]: \t и \n допустимы.
    for (const QChar ch : text) {
        const ushort c = ch.unicode();
        if ((c <= 0x08) || (c >= 0x0b && c <= 0x1f) || c == 0x7f)
            return true;
    }
    return false;
}

} // namespace

// --- BoundedOutput -----------------------------------------------------------------

BoundedOutput::BoundedOutput(qsizetype headChars, qsizetype tailChars)
    : m_headFree(qMax<qsizetype>(0, headChars)), m_tailLimit(qMax<qsizetype>(0, tailChars))
{
}

void BoundedOutput::append(const QString &input)
{
    if (input.isEmpty())
        return;
    QString text = input;
    if (m_headFree > 0) {
        const QString piece = text.left(m_headFree);
        m_head += piece;
        m_headFree -= piece.size();
        if (piece.size() == text.size())
            return;
        text = text.mid(piece.size());
    }
    m_tail.push_back(text);
    m_tailChars += text.size();
    qsizetype excess = m_tailChars - m_tailLimit;
    while (excess > 0) {
        QString &first = m_tail.front();
        qsizetype removed = 0;
        if (first.size() <= excess) {
            removed = first.size();
            m_tail.pop_front();
        } else {
            first = first.mid(excess);
            removed = excess;
        }
        m_tailChars -= removed;
        m_dropped += removed;
        excess -= removed;
    }
}

QString BoundedOutput::text() const
{
    QString tail;
    tail.reserve(m_tailChars);
    for (const QString &part : m_tail)
        tail += part;
    if (m_dropped)
        return m_head + outputMarker(m_dropped) + tail;
    return m_head + tail;
}

// --- CommandOutputText -------------------------------------------------------------

CommandOutputText::CommandOutputText(const QString &text, std::optional<std::pair<int, int>> retain)
    : m_retain(retain)
{
    reset(text);
}

void CommandOutputText::reset(const QString &text)
{
    m_completed.clear();
    m_line.clear();
    m_column = 0;
    m_mode = Mode::Text;
    m_parameters.clear();
    m_droppedLines = 0;
    feed(text);
}

void CommandOutputText::feed(const QString &chunk)
{
    if (m_mode == Mode::Text && m_column == m_line.size()) {
        // Под PTY строки заканчиваются \r\n: для посимвольного разбора это \n,
        // пока \r не остался последним символом фрагмента.
        QString normalized = chunk;
        normalized.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
        if (!hasNonPlain(normalized)) {
            feedPlain(normalized);
            enforceLimits();
            return;
        }
    }
    feedSlow(chunk);
    enforceLimits();
}

void CommandOutputText::feedPlain(const QString &text)
{
    const qsizetype separator = text.indexOf(QLatin1Char('\n'));
    if (separator < 0) {
        m_line += text;
        m_column = m_line.size();
        return;
    }
    m_completed.append(m_line + text.left(separator) + QLatin1Char('\n'));
    m_line.clear();
    const QString rest = text.mid(separator + 1);
    if (!rest.isEmpty()) {
        QStringList parts = rest.split(QLatin1Char('\n'));
        const QString last = parts.takeLast();
        for (const QString &part : parts)
            m_completed.append(part + QLatin1Char('\n'));
        m_line = last;
    }
    m_column = m_line.size();
}

void CommandOutputText::putChar(QChar ch)
{
    if (m_column >= m_line.size()) {
        m_line += QString(m_column - m_line.size(), QLatin1Char(' '));
        m_line += ch;
    } else {
        m_line[m_column] = ch;
    }
    ++m_column;
}

void CommandOutputText::feedSlow(const QString &chunk)
{
    for (const QChar ch : chunk) {
        const ushort c = ch.unicode();
        if (m_mode == Mode::Osc || m_mode == Mode::OscEscape) {
            if (c == 0x07 || (m_mode == Mode::OscEscape && ch == QLatin1Char('\\')))
                m_mode = Mode::Text;
            else
                m_mode = c == 0x1b ? Mode::OscEscape : Mode::Osc;
            continue;
        }
        if (m_mode == Mode::Escape) {
            m_mode = ch == QLatin1Char('[') ? Mode::Csi : ch == QLatin1Char(']') ? Mode::Osc : Mode::Text;
            m_parameters.clear();
            continue;
        }
        if (m_mode == Mode::Csi) {
            if (c >= '@' && c <= '~') {
                control(ch);
                m_mode = Mode::Text;
            } else if (m_parameters.size() < 128) {
                m_parameters += ch;
            } else {
                m_mode = Mode::Text;
            }
            continue;
        }
        if (c == 0x1b) {
            m_mode = Mode::Escape;
        } else if (ch == QLatin1Char('\r')) {
            m_column = 0;
        } else if (ch == QLatin1Char('\n')) {
            m_completed.append(m_line + QLatin1Char('\n'));
            m_line.clear();
            m_column = 0;
        } else if (ch == QLatin1Char('\b')) {
            m_column = qMax<qsizetype>(0, m_column - 1);
        } else if (ch == QLatin1Char('\t') || (c >= ' ' && c != 0x7f)) {
            putChar(ch);
        }
    }
}

void CommandOutputText::enforceLimits()
{
    if (m_line.size() > MaxLineChars) {
        m_line.truncate(MaxLineChars);
        m_column = qMin(m_column, MaxLineChars);
    }
    if (!m_retain)
        return;
    const int head = m_retain->first;
    const int tail = m_retain->second;
    const qsizetype count = m_completed.size();
    if (count > head + tail + RetainSlackLines) {
        m_completed.remove(head, count - tail - head);
        m_droppedLines += count - tail - head;
    }
}

void CommandOutputText::control(QChar final)
{
    // Цвета SGR и неподдерживаемые последовательности поглощаются без отрисовки.
    static const QRegularExpression params(QStringLiteral("^[0-9]*(;[0-9]*)*$"));
    if (!params.match(m_parameters).hasMatch())
        return;
    const int n = m_parameters.section(QLatin1Char(';'), 0, 0).toInt();
    switch (final.unicode()) {
    case 'K':
        if (n == 0) {
            if (m_column < m_line.size())
                m_line.truncate(m_column);
        } else if (n == 1) {
            for (qsizetype i = 0; i < qMin(m_column + 1, m_line.size()); ++i)
                m_line[i] = QLatin1Char(' ');
        } else if (n == 2) {
            m_line.clear();
        }
        break;
    case 'G':
        m_column = qMin<qsizetype>(16384, qMax(1, n) - 1);
        break;
    case 'C':
        m_column = qMin<qsizetype>(16384, m_column + qMax(1, n));
        break;
    case 'D':
        m_column = qMax<qsizetype>(0, m_column - qMax(1, n));
        break;
    default:
        break;
    }
}

QString CommandOutputText::text() const
{
    return m_completed.join(QString()) + m_line;
}

QStringList CommandOutputText::drainCompleted()
{
    QStringList lines;
    lines.swap(m_completed);
    return lines;
}

QString CommandOutputText::headText(qsizetype limit) const
{
    QString out;
    qsizetype remaining = limit;
    for (const QString &line : m_completed) {
        const QString piece = line.left(remaining);
        out += piece;
        remaining -= piece.size();
        if (remaining <= 0)
            return out;
    }
    out += m_line.left(remaining);
    return out;
}

CommandOutputText::Preview CommandOutputText::previewParts(int headLines, int tailLines, int lineChars) const
{
    auto segment = [lineChars](const QString &line) { return line.left(qMin<qsizetype>(line.size() - 1, lineChars)); };
    Preview preview;
    const QString current = m_line.left(lineChars);
    for (qsizetype i = 0; i < qMin<qsizetype>(headLines, m_completed.size()); ++i)
        preview.head.append(segment(m_completed.at(i)));
    if (preview.head.size() < headLines && !m_droppedLines)
        preview.head.append(current);
    if (tailLines > 1) {
        const qsizetype from = qMax<qsizetype>(0, m_completed.size() - (tailLines - 1));
        for (qsizetype i = from; i < m_completed.size(); ++i)
            preview.tail.append(segment(m_completed.at(i)));
    }
    preview.tail.append(current);
    preview.newlines = m_droppedLines + m_completed.size();
    preview.empty = m_completed.isEmpty() && !m_droppedLines && m_line.isEmpty();
    return preview;
}

} // namespace dno
