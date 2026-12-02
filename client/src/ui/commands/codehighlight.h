#pragma once

#include "ui/commands/shellhighlight.h"

#include <QPointer>
#include <QStringList>
#include <QTimer>

namespace dno {

class CoreConnection;

// Подсветка языков редактора кода, кроме Bash. Лексический разбор - в ядре лексерами pygments
// (POST /text/highlight), здесь только раскраска по отрезкам строк. До ответа ядра остаётся
// прежняя раскраска, устаревший ответ (текст уже изменён) отбрасывается.
class CoreSyntaxHighlighter : public ThemedHighlighter
{
    Q_OBJECT

public:
    CoreSyntaxHighlighter(QTextDocument *document, QString language);

    // Соединение с ядром задаёт главное окно; без него подсветки нет.
    static void setConnection(CoreConnection *connection);
    static CoreConnection *connection();
    // Языки, которые размечает ядро (core/text/highlight.py, LANGUAGES).
    static const QStringList &languages();

    QString language() const { return m_language; }
    // Разметка текущего текста получена (для тестов).
    bool isReady() const { return m_readyRevision == m_revision; }
    void refreshTheme(const QPalette &palette) override;

signals:
    void spansUpdated();

protected:
    void highlightBlock(const QString &text) override;

private:
    void contentsChanged(int position, int removed, int added);
    void request();

    QString m_language;
    QHash<QString, QTextCharFormat> m_formats;
    QList<QList<std::tuple<int, int, QString>>> m_lines;
    QTimer m_timer;
    int m_revision = 0;
    int m_readyRevision = -1;
    bool m_inFlight = false;
};

} // namespace dno
