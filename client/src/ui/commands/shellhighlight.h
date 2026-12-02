#pragma once

#include <QHash>
#include <QList>
#include <QPalette>
#include <QString>
#include <QSyntaxHighlighter>
#include <QTextCharFormat>

#include <tuple>
#include <vector>

namespace dno {

// Подсветка Bash для редакторов команд.
// Это лексер только для отображения, не разбор и не проверка команды.
struct ShellSpan {
    int start;
    int end;
    QString role;  // keyword, command, comment, string, variable, parameter, operator, option, number, shebang
};

// Незакрытая кавычка и ожидаемые концы heredoc для следующей строки.
struct ShellState {
    struct Heredoc {
        QString delimiter;
        bool stripTabs = false;
        bool interpolate = false;
        bool operator==(const Heredoc &other) const
        {
            return delimiter == other.delimiter && stripTabs == other.stripTabs && interpolate == other.interpolate;
        }
    };
    QString quote;
    QList<Heredoc> pending;
    bool operator==(const ShellState &other) const { return quote == other.quote && pending == other.pending; }
};

// Токены строки (индексы QString) и состояние для следующей строки.
std::pair<QList<ShellSpan>, ShellState> shellSpans(const QString &text, const ShellState &state = {});

// Общая палитра подсветки для светлой и тёмной темы.
QHash<QString, QTextCharFormat> syntaxFormats(const QPalette &palette);

// Подсветка с палитрой темы: Bash (здесь) и остальные языки (CoreSyntaxHighlighter).
class ThemedHighlighter : public QSyntaxHighlighter
{
    Q_OBJECT

public:
    using QSyntaxHighlighter::QSyntaxHighlighter;
    virtual void refreshTheme(const QPalette &palette) = 0;
};

class BashSyntaxHighlighter : public ThemedHighlighter
{
    Q_OBJECT

public:
    explicit BashSyntaxHighlighter(QTextDocument *document);
    void refreshTheme(const QPalette &palette) override;

protected:
    void highlightBlock(const QString &text) override;

private:
    QHash<QString, QTextCharFormat> m_formats;
    std::vector<ShellState> m_states{ShellState{}};
};

} // namespace dno
