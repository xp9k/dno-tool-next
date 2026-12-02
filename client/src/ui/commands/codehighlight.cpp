#include "ui/commands/codehighlight.h"

#include "core/coreconnection.h"

#include <QApplication>
#include <QJsonArray>
#include <QTextDocument>

namespace dno {

namespace {

QPointer<CoreConnection> &sharedConnection()
{
    static QPointer<CoreConnection> connection;
    return connection;
}

} // namespace

CoreSyntaxHighlighter::CoreSyntaxHighlighter(QTextDocument *document, QString language)
    : ThemedHighlighter(document), m_language(std::move(language))
{
    m_formats = syntaxFormats(QApplication::palette());
    // Правки пачкой (вставка, ввод подряд) дают один запрос.
    m_timer.setSingleShot(true);
    m_timer.setInterval(0);
    connect(&m_timer, &QTimer::timeout, this, &CoreSyntaxHighlighter::request);
    connect(document, &QTextDocument::contentsChange, this, &CoreSyntaxHighlighter::contentsChanged);
    m_timer.start();
}

void CoreSyntaxHighlighter::setConnection(CoreConnection *connection)
{
    sharedConnection() = connection;
}

CoreConnection *CoreSyntaxHighlighter::connection()
{
    return sharedConnection();
}

const QStringList &CoreSyntaxHighlighter::languages()
{
    static const QStringList list{QStringLiteral("Python"), QStringLiteral("JSON"), QStringLiteral("YAML"),
                                  QStringLiteral("PHP"),    QStringLiteral("HTML"), QStringLiteral("CSS"),
                                  QStringLiteral("JavaScript"), QStringLiteral("SQL"), QStringLiteral("INI"),
                                  QStringLiteral("Conf"),   QStringLiteral("Env")};
    return list;
}

void CoreSyntaxHighlighter::refreshTheme(const QPalette &palette)
{
    m_formats = syntaxFormats(palette);
    rehighlight();
}

void CoreSyntaxHighlighter::contentsChanged(int, int removed, int added)
{
    if (!removed && !added)
        return;
    ++m_revision;
    m_timer.start();
}

void CoreSyntaxHighlighter::request()
{
    // Один запрос за раз: ответ на устаревший текст запускает следующий.
    CoreConnection *core = connection();
    if (!core || !document() || m_inFlight)
        return;
    m_inFlight = true;
    const int revision = m_revision;
    core->request("POST", QStringLiteral("/text/highlight"),
                  QJsonObject{{QStringLiteral("language"), m_language}, {QStringLiteral("text"), document()->toPlainText()}},
                  {}, this, [this, revision](const ApiResult &result) {
                      m_inFlight = false;
                      if (revision != m_revision) {
                          request();
                          return;
                      }
                      if (!result.ok)
                          return;
                      m_lines.clear();
                      for (const QJsonValue &line : result.object().value(QStringLiteral("lines")).toArray()) {
                          QList<std::tuple<int, int, QString>> spans;
                          for (const QJsonValue &span : line.toArray()) {
                              const QJsonArray parts = span.toArray();
                              spans.append({parts.at(0).toInt(), parts.at(1).toInt(), parts.at(2).toString()});
                          }
                          m_lines.append(spans);
                      }
                      m_readyRevision = revision;
                      rehighlight();
                      emit spansUpdated();
                  });
}

void CoreSyntaxHighlighter::highlightBlock(const QString &)
{
    const int line = currentBlock().blockNumber();
    if (line < 0 || line >= m_lines.size())
        return;
    for (const auto &[start, length, role] : m_lines.at(line)) {
        const auto format = m_formats.constFind(role);
        if (format != m_formats.constEnd())
            setFormat(start, length, *format);
    }
}

} // namespace dno
