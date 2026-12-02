#pragma once

#include <QList>
#include <QString>
#include <QStringList>

#include <deque>
#include <optional>
#include <utility>

namespace dno {

// Накопитель вывода: начало и конец, середина отбрасывается с пометкой.
class BoundedOutput
{
public:
    // Пределы итога хоста: 256 Ки символов начала и 16 Ми символов всего.
    static constexpr qsizetype DefaultHeadChars = 256 * 1024;
    static constexpr qsizetype DefaultTailChars = 16 * 1024 * 1024 - DefaultHeadChars;

    explicit BoundedOutput(qsizetype headChars = DefaultHeadChars, qsizetype tailChars = DefaultTailChars);
    void append(const QString &text);
    QString text() const;
    bool isEmpty() const { return m_head.isEmpty() && m_tail.empty(); }

private:
    QString m_head;
    qsizetype m_headFree;
    std::deque<QString> m_tail;
    qsizetype m_tailChars = 0;
    qsizetype m_tailLimit;
    qsizetype m_dropped = 0;
};

// Отображение вывода команды: журнал с изменяемой последней строкой, разбор CR,
// backspace и ANSI.
class CommandOutputText
{
public:
    struct Preview {
        QStringList head;
        QStringList tail;
        qint64 newlines = 0;
        bool empty = true;
    };

    // Строка без перевода не растёт дальше этого.
    static constexpr qsizetype MaxLineChars = 1024 * 1024;

    // retain=(начало, конец): хранить только эти строки (для превью), память O(1).
    explicit CommandOutputText(const QString &text = {},
                               std::optional<std::pair<int, int>> retain = std::nullopt);

    void reset(const QString &text = {});
    void feed(const QString &chunk);
    QString text() const;
    // Незавершённая последняя строка: единственная часть, которая меняется.
    QString currentLine() const { return m_line; }
    // Забрать завершённые строки (каждая с «\n»).
    QStringList drainCompleted();
    // Начало текста не длиннее limit, без сборки всего текста.
    QString headText(qsizetype limit) const;
    // Первые и последние строки и их число.
    Preview previewParts(int headLines, int tailLines, int lineChars) const;

private:
    enum class Mode { Text, Escape, Csi, Osc, OscEscape };

    void feedPlain(const QString &text);
    void feedSlow(const QString &chunk);
    void enforceLimits();
    void control(QChar final);
    void putChar(QChar ch);

    QStringList m_completed;
    QString m_line;
    qsizetype m_column = 0;
    Mode m_mode = Mode::Text;
    QString m_parameters;
    qint64 m_droppedLines = 0;
    std::optional<std::pair<int, int>> m_retain;
};

} // namespace dno
