#include "ui/sftp/remotefilepreview.h"

#include "core/coreconnection.h"
#include "ui/common/icons.h"
#include "ui/commands/scripteditor.h"

#include <QCloseEvent>
#include <QFile>
#include <QFileDialog>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QJsonObject>
#include <QKeySequence>
#include <QLabel>
#include <QMenuBar>
#include <QMessageBox>
#include <QPushButton>
#include <QRegularExpression>
#include <QTimer>
#include <QVBoxLayout>

#include <array>

namespace dno {

namespace {

constexpr qsizetype MaxRemoteTextBytes = 10 * 1024 * 1024;

// Windows-1251, байты 0x80..0xFF; 0 - байт не определён (0x98).
constexpr std::array<char16_t, 128> Cp1251{
    0x0402, 0x0403, 0x201A, 0x0453, 0x201E, 0x2026, 0x2020, 0x2021, 0x20AC, 0x2030, 0x0409, 0x2039, 0x040A, 0x040C,
    0x040B, 0x040F, 0x0452, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014, 0x0000, 0x2122, 0x0459, 0x203A,
    0x045A, 0x045C, 0x045B, 0x045F, 0x00A0, 0x040E, 0x045E, 0x0408, 0x00A4, 0x0490, 0x00A6, 0x00A7, 0x0401, 0x00A9,
    0x0404, 0x00AB, 0x00AC, 0x00AD, 0x00AE, 0x0407, 0x00B0, 0x00B1, 0x0406, 0x0456, 0x0491, 0x00B5, 0x00B6, 0x00B7,
    0x0451, 0x2116, 0x0454, 0x00BB, 0x0458, 0x0405, 0x0455, 0x0457, 0x0410, 0x0411, 0x0412, 0x0413, 0x0414, 0x0415,
    0x0416, 0x0417, 0x0418, 0x0419, 0x041A, 0x041B, 0x041C, 0x041D, 0x041E, 0x041F, 0x0420, 0x0421, 0x0422, 0x0423,
    0x0424, 0x0425, 0x0426, 0x0427, 0x0428, 0x0429, 0x042A, 0x042B, 0x042C, 0x042D, 0x042E, 0x042F, 0x0430, 0x0431,
    0x0432, 0x0433, 0x0434, 0x0435, 0x0436, 0x0437, 0x0438, 0x0439, 0x043A, 0x043B, 0x043C, 0x043D, 0x043E, 0x043F,
    0x0440, 0x0441, 0x0442, 0x0443, 0x0444, 0x0445, 0x0446, 0x0447, 0x0448, 0x0449, 0x044A, 0x044B, 0x044C, 0x044D,
    0x044E, 0x044F,
};

const QByteArray BomUtf8("\xEF\xBB\xBF", 3);
const QByteArray BomUtf16Le("\xFF\xFE", 2);
const QByteArray BomUtf16Be("\xFE\xFF", 2);

QString decodeError(const QString &codec, const QByteArray &data, qsizetype start, qsizetype end, const QString &reason)
{
    if (end - start == 1)
        return QStringLiteral("'%1' codec can't decode byte 0x%2 in position %3: %4")
            .arg(codec)
            .arg(quint8(data[start]), 2, 16, QLatin1Char('0'))
            .arg(start)
            .arg(reason);
    return QStringLiteral("'%1' codec can't decode bytes in position %2-%3: %4").arg(codec).arg(start).arg(end - 1).arg(reason);
}

QString encodeError(const QString &codec, char32_t ch, qsizetype position, const QString &reason)
{
    QString escaped;
    if (ch <= 0xff)
        escaped = QStringLiteral("\\x%1").arg(uint(ch), 2, 16, QLatin1Char('0'));
    else if (ch <= 0xffff)
        escaped = QStringLiteral("\\u%1").arg(uint(ch), 4, 16, QLatin1Char('0'));
    else
        escaped = QStringLiteral("\\U%1").arg(uint(ch), 8, 16, QLatin1Char('0'));
    return QStringLiteral("'%1' codec can't encode character '%2' in position %3: %4").arg(codec, escaped).arg(position).arg(reason);
}

std::optional<QString> decodeUtf8(const QByteArray &data, QString *error)
{
    QString out;
    const qsizetype n = data.size();
    qsizetype pos = 0;
    while (pos < n) {
        const quint8 b0 = quint8(data[pos]);
        if (b0 < 0x80) {
            out += QChar(b0);
            ++pos;
            continue;
        }
        int need = 0;
        if (b0 >= 0xC2 && b0 <= 0xDF)
            need = 1;
        else if (b0 >= 0xE0 && b0 <= 0xEF)
            need = 2;
        else if (b0 >= 0xF0 && b0 <= 0xF4)
            need = 3;
        else {
            *error = decodeError(QStringLiteral("utf-8"), data, pos, pos + 1, QStringLiteral("invalid start byte"));
            return std::nullopt;
        }
        char32_t code = b0 & (need == 1 ? 0x1F : need == 2 ? 0x0F : 0x07);
        for (int k = 1; k <= need; ++k) {
            if (pos + k >= n) {
                *error = decodeError(QStringLiteral("utf-8"), data, pos, n, QStringLiteral("unexpected end of data"));
                return std::nullopt;
            }
            const quint8 c = quint8(data[pos + k]);
            quint8 low = 0x80, high = 0xBF;
            if (k == 1) {
                if (b0 == 0xE0)
                    low = 0xA0;
                else if (b0 == 0xED)
                    high = 0x9F;
                else if (b0 == 0xF0)
                    low = 0x90;
                else if (b0 == 0xF4)
                    high = 0x8F;
            }
            if (c < low || c > high) {
                *error = decodeError(QStringLiteral("utf-8"), data, pos, pos + k, QStringLiteral("invalid continuation byte"));
                return std::nullopt;
            }
            code = (code << 6) | (c & 0x3F);
        }
        out += QString::fromUcs4(&code, 1);
        pos += need + 1;
    }
    return out;
}

std::optional<QString> decodeUtf16(const QByteArray &data, bool little, const QString &codec, QString *error)
{
    QString out;
    const qsizetype n = data.size();
    auto unit = [&data, little](qsizetype pos) {
        const quint8 a = quint8(data[pos]);
        const quint8 b = quint8(data[pos + 1]);
        return little ? char16_t(a | (b << 8)) : char16_t((a << 8) | b);
    };
    qsizetype pos = 0;
    while (pos + 1 < n) {
        const char16_t u = unit(pos);
        if (u < 0xD800 || u > 0xDFFF) {
            out += QChar(u);
            pos += 2;
        } else if (u >= 0xDC00) {
            *error = decodeError(codec, data, pos, pos + 2, QStringLiteral("illegal encoding"));
            return std::nullopt;
        } else if (pos + 3 >= n) {
            *error = decodeError(codec, data, pos, n, QStringLiteral("unexpected end of data"));
            return std::nullopt;
        } else {
            const char16_t low = unit(pos + 2);
            if (low < 0xDC00 || low > 0xDFFF) {
                *error = decodeError(codec, data, pos, pos + 2, QStringLiteral("illegal UTF-16 surrogate"));
                return std::nullopt;
            }
            out += QChar(u);
            out += QChar(low);
            pos += 4;
        }
    }
    if (pos < n) {
        *error = decodeError(codec, data, pos, n, QStringLiteral("truncated data"));
        return std::nullopt;
    }
    return out;
}

std::optional<QString> decodeCp1251(const QByteArray &data, QString *error)
{
    QString out;
    out.reserve(data.size());
    for (qsizetype pos = 0; pos < data.size(); ++pos) {
        const quint8 b = quint8(data[pos]);
        if (b < 0x80) {
            out += QChar(b);
            continue;
        }
        const char16_t mapped = Cp1251[b - 0x80];
        if (!mapped) {
            *error = decodeError(QStringLiteral("charmap"), data, pos, pos + 1, QStringLiteral("character maps to <undefined>"));
            return std::nullopt;
        }
        out += QChar(mapped);
    }
    return out;
}

// Кодовые точки строки; одиночный суррогат остаётся отдельной точкой.
QList<char32_t> codePoints(const QString &text)
{
    QList<char32_t> points;
    for (qsizetype i = 0; i < text.size(); ++i) {
        const QChar c = text[i];
        if (c.isHighSurrogate() && i + 1 < text.size() && text[i + 1].isLowSurrogate()) {
            points.append(QChar::surrogateToUcs4(c, text[i + 1]));
            ++i;
        } else {
            points.append(c.unicode());
        }
    }
    return points;
}

} // namespace

QStringList remoteTextEncodings()
{
    return {QStringLiteral("utf-8"), QStringLiteral("utf-8-sig"), QStringLiteral("utf-16-le"), QStringLiteral("utf-16-be"),
            QStringLiteral("cp1251")};
}

QString syntaxLanguage(const QString &filename)
{
    QString name = filename;
    name.replace(QLatin1Char('\\'), QLatin1Char('/'));
    name = name.section(QLatin1Char('/'), -1).toLower();
    if (name == QLatin1String(".env") || name.startsWith(QLatin1String(".env.")) || name.endsWith(QLatin1String(".env")))
        return QStringLiteral("Env");
    static const QStringList bashFiles{QStringLiteral(".bashrc"), QStringLiteral(".bash_profile"), QStringLiteral(".bash_login"),
                                       QStringLiteral(".profile"), QStringLiteral(".bash_logout")};
    if (bashFiles.contains(name))
        return QStringLiteral("Bash");
    // Расширение по правилам os.path.splitext: точки в начале имени не считаются.
    QString extension;
    const int dot = int(name.lastIndexOf(QLatin1Char('.')));
    if (dot > 0) {
        for (int i = 0; i < dot; ++i) {
            if (name[i] != QLatin1Char('.')) {
                extension = name.mid(dot);
                break;
            }
        }
    }
    static const QHash<QString, QString> languages{
        {QStringLiteral(".sh"), QStringLiteral("Bash")},       {QStringLiteral(".bash"), QStringLiteral("Bash")},
        {QStringLiteral(".py"), QStringLiteral("Python")},     {QStringLiteral(".pyw"), QStringLiteral("Python")},
        {QStringLiteral(".json"), QStringLiteral("JSON")},     {QStringLiteral(".yaml"), QStringLiteral("YAML")},
        {QStringLiteral(".yml"), QStringLiteral("YAML")},      {QStringLiteral(".php"), QStringLiteral("PHP")},
        {QStringLiteral(".html"), QStringLiteral("HTML")},     {QStringLiteral(".htm"), QStringLiteral("HTML")},
        {QStringLiteral(".css"), QStringLiteral("CSS")},       {QStringLiteral(".js"), QStringLiteral("JavaScript")},
        {QStringLiteral(".jsx"), QStringLiteral("JavaScript")}, {QStringLiteral(".mjs"), QStringLiteral("JavaScript")},
        {QStringLiteral(".cjs"), QStringLiteral("JavaScript")}, {QStringLiteral(".sql"), QStringLiteral("SQL")},
        {QStringLiteral(".ini"), QStringLiteral("INI")},       {QStringLiteral(".cfg"), QStringLiteral("INI")},
        {QStringLiteral(".conf"), QStringLiteral("Conf")},
    };
    return languages.value(extension, QStringLiteral("Обычный текст"));
}

std::optional<QPair<QString, RemoteTextFormat>> RemoteTextFormat::decode(const QByteArray &input, const QString &requested,
                                                                         QString *error)
{
    QByteArray data = input;
    QByteArray bom;
    QString encoding = requested;
    const QList<QPair<QByteArray, QString>> boms{{BomUtf8, QStringLiteral("utf-8")},
                                                 {BomUtf16Le, QStringLiteral("utf-16-le")},
                                                 {BomUtf16Be, QStringLiteral("utf-16-be")}};
    for (const auto &[prefix, codec] : boms) {
        if (data.startsWith(prefix)) {
            bom = prefix;
            encoding = codec;
            data = data.mid(prefix.size());
            break;
        }
    }
    if (encoding.isEmpty())
        encoding = QStringLiteral("utf-8");
    if (encoding == QLatin1String("utf-8-sig")) {
        encoding = QStringLiteral("utf-8");
        bom = BomUtf8;
    }
    QString problem;
    std::optional<QString> text;
    if (encoding == QLatin1String("utf-8"))
        text = decodeUtf8(data, &problem);
    else if (encoding == QLatin1String("utf-16-le"))
        text = decodeUtf16(data, true, encoding, &problem);
    else if (encoding == QLatin1String("utf-16-be"))
        text = decodeUtf16(data, false, encoding, &problem);
    else if (encoding == QLatin1String("cp1251"))
        text = decodeCp1251(data, &problem);
    else
        problem = QStringLiteral("unknown encoding: %1").arg(encoding);
    if (!text) {
        if (error)
            *error = problem;
        return std::nullopt;
    }
    // Окончания строк: единый вид запоминается, смешанные - пусто.
    static const QRegularExpression endings(QStringLiteral("\r\n|\r|\n"));
    QSet<QString> found;
    QRegularExpressionMatchIterator it = endings.globalMatch(*text);
    while (it.hasNext() && found.size() < 2)
        found.insert(it.next().captured());
    RemoteTextFormat format;
    format.encoding = encoding;
    format.bom = bom;
    if (found.isEmpty())
        format.newline = QStringLiteral("\n");
    else if (found.size() == 1)
        format.newline = *found.begin();
    else
        format.newline = std::nullopt;
    QString normalized = *text;
    normalized.replace(QLatin1String("\r\n"), QLatin1String("\n"));
    normalized.replace(QLatin1Char('\r'), QLatin1Char('\n'));
    return QPair<QString, RemoteTextFormat>(normalized, format);
}

std::optional<QByteArray> RemoteTextFormat::encode(const QString &input, QString *error) const
{
    if (!newline) {
        if (error)
            *error = QStringLiteral("Выберите единый формат окончаний строк");
        return std::nullopt;
    }
    QString text = input;
    text.replace(QLatin1Char('\n'), *newline);
    const QList<char32_t> points = codePoints(text);
    QByteArray out = bom;
    const bool utf16 = encoding == QLatin1String("utf-16-le") || encoding == QLatin1String("utf-16-be");
    const bool little = encoding == QLatin1String("utf-16-le");
    for (qsizetype i = 0; i < points.size(); ++i) {
        const char32_t ch = points[i];
        if (encoding == QLatin1String("cp1251")) {
            if (ch < 0x80) {
                out += char(ch);
                continue;
            }
            int index = -1;
            for (int k = 0; k < int(Cp1251.size()); ++k) {
                if (Cp1251[size_t(k)] && Cp1251[size_t(k)] == ch) {
                    index = k;
                    break;
                }
            }
            if (index < 0) {
                if (error)
                    *error = encodeError(QStringLiteral("charmap"), ch, i, QStringLiteral("character maps to <undefined>"));
                return std::nullopt;
            }
            out += char(0x80 + index);
            continue;
        }
        if (ch >= 0xD800 && ch <= 0xDFFF) {
            if (error)
                *error = encodeError(encoding, ch, i, QStringLiteral("surrogates not allowed"));
            return std::nullopt;
        }
        if (utf16) {
            const QString piece = QString::fromUcs4(&ch, 1);
            for (const QChar unit : piece) {
                const char16_t u = unit.unicode();
                if (little) {
                    out += char(u & 0xFF);
                    out += char(u >> 8);
                } else {
                    out += char(u >> 8);
                    out += char(u & 0xFF);
                }
            }
        } else {
            out += QString::fromUcs4(&ch, 1).toUtf8();
        }
    }
    return out;
}

// --- RemoteFilePreviewDialog --------------------------------------------------------------

RemoteFilePreviewDialog::RemoteFilePreviewDialog(const QString &filename, const QString &remotePath, CoreConnection *connection,
                                                 const QString &sessionPath, QWidget *parent)
    : QDialog(parent), m_filename(filename), m_remotePath(remotePath), m_connection(connection), m_sessionPath(sessionPath)
{
    setSizeGripEnabled(true);
    resize(1000, 700);
    auto *layout = new QVBoxLayout(this);
    auto *menu = new QMenuBar(this);
    menu->setNativeMenuBar(false);
    QMenu *fileMenu = menu->addMenu(QStringLiteral("📁 Файл"));
    layout->setMenuBar(menu);
    m_remoteAction = fileMenu->addAction(icons::icon(QStringLiteral("menu_save")), QStringLiteral("Сохранить на сервер"));
    m_remoteAction->setShortcut(QKeySequence(QStringLiteral("Ctrl+S")));
    addAction(m_remoteAction);
    connect(m_remoteAction, &QAction::triggered, this, [this] { saveToRemote(); });
    m_localAction = fileMenu->addAction(icons::icon(QStringLiteral("menu_export")), QStringLiteral("Сохранить локальную копию"));
    m_localAction->setShortcut(QKeySequence(QStringLiteral("Ctrl+Shift+S")));
    connect(m_localAction, &QAction::triggered, this, [this] { saveFile(); });
    addAction(m_localAction);
    m_reloadAction = fileMenu->addAction(icons::icon(QStringLiteral("menu_refresh")), QStringLiteral("Перечитать с сервера"));
    connect(m_reloadAction, &QAction::triggered, this, &RemoteFilePreviewDialog::reloadFile);
    fileMenu->addSeparator();
    QAction *close = fileMenu->addAction(icons::icon(QStringLiteral("menu_exit")), QStringLiteral("Закрыть"));
    connect(close, &QAction::triggered, this, &RemoteFilePreviewDialog::reject);
    m_status = new QLabel;
    m_status->setTextFormat(Qt::PlainText);
    m_status->setWordWrap(true);
    m_status->setTextInteractionFlags(Qt::TextSelectableByMouse);
    layout->addWidget(m_status);
    m_editor = new ScriptEditor(this);
    m_editor->attachMenuBar(menu);
    if (m_editor->saveAction())
        m_editor->saveAction()->setShortcut(QKeySequence());
    m_editor->setLanguage(syntaxLanguage(filename));
    connect(m_editor, &ScriptEditor::saveRequested, this, [this] { saveToRemote(); });
    layout->addWidget(m_editor, 1);
    // Локальная копия сохраняется только из меню «Файл»: отдельной кнопки внизу нет.
    auto *buttons = new QHBoxLayout;
    buttons->addStretch();
    m_saveButton = new QPushButton(QStringLiteral("Сохранить на сервер"));
    connect(m_saveButton, &QPushButton::clicked, this, [this] { saveToRemote(); });
    buttons->addWidget(m_saveButton);
    m_closeButton = new QPushButton(QStringLiteral("Закрыть"));
    connect(m_closeButton, &QPushButton::clicked, this, &RemoteFilePreviewDialog::reject);
    buttons->addWidget(m_closeButton);
    for (QPushButton *button : {m_saveButton, m_closeButton})
        button->setAutoDefault(false);
    layout->addLayout(buttons);
    connect(m_editor->editor()->document(), &QTextDocument::modificationChanged, this, [this] { updateWindowTitle(); });
    setBusy(false);
    if (m_connection && !m_remotePath.isEmpty())
        QTimer::singleShot(0, this, &RemoteFilePreviewDialog::reloadFile);
}

bool RemoteFilePreviewDialog::isModified() const
{
    return m_editor->editor()->document()->isModified();
}

QString RemoteFilePreviewDialog::content() const
{
    return m_editor->editor()->toPlainText();
}

void RemoteFilePreviewDialog::setBusy(bool busy)
{
    m_busy = busy;
    const bool writable = m_loaded && !busy;
    m_editor->setReadOnly(!writable);
    const bool remote = writable && m_connection && !m_remotePath.isEmpty();
    m_editor->setSaveEnabled(remote);
    m_remoteAction->setEnabled(remote);
    m_saveButton->setEnabled(remote);
    m_localAction->setEnabled(writable);
    m_reloadAction->setEnabled(!busy && m_connection && !m_remotePath.isEmpty());
    updateWindowTitle();
    if (busy)
        m_status->setText(m_status->text() + QStringLiteral("  ·  Выполняется операция…"));
}

void RemoteFilePreviewDialog::updateWindowTitle()
{
    setWindowTitle((isModified() ? QStringLiteral("* ") : QString()) + QStringLiteral("Редактирование файла: ") + m_filename);
    QString newline = QStringLiteral("Смешанные");
    if (m_format.newline) {
        if (*m_format.newline == QLatin1String("\n"))
            newline = QStringLiteral("LF");
        else if (*m_format.newline == QLatin1String("\r\n"))
            newline = QStringLiteral("CRLF");
        else if (*m_format.newline == QLatin1String("\r"))
            newline = QStringLiteral("CR");
    }
    const QString state = m_loaded ? (isModified() ? QStringLiteral("Изменён") : QStringLiteral("Сохранён")) : QStringLiteral("Не загружен");
    m_status->setText(QStringLiteral("%1\n%2%3  ·  %4  ·  %5")
                          .arg(m_remotePath.isEmpty() ? m_filename : m_remotePath, m_format.encoding,
                               m_format.bom.isEmpty() ? QString() : QStringLiteral(" + BOM"), newline, state));
}

bool RemoteFilePreviewDialog::installBytes(const QByteArray &data)
{
    if (data.size() > MaxRemoteTextBytes) {
        QMessageBox::warning(this, QStringLiteral("Файл слишком большой"), QStringLiteral("Файл превышает 10 МБ"));
        return false;
    }
    QString encoding;
    std::optional<QPair<QString, RemoteTextFormat>> decoded;
    while (true) {
        QString error;
        decoded = RemoteTextFormat::decode(data, encoding, &error);
        if (decoded)
            break;
        bool ok = false;
        encoding = QInputDialog::getItem(this, QStringLiteral("Кодировка файла"),
                                         QStringLiteral("Не удалось декодировать файл: %1\nВыберите кодировку:").arg(error),
                                         remoteTextEncodings(), 4, false, &ok);
        if (!ok)
            return false;
    }
    m_format = decoded->second;
    m_baseline = data;
    m_loaded = true;
    m_editor->editor()->setPlainText(decoded->first);
    m_editor->editor()->document()->setModified(false);
    updateWindowTitle();
    return true;
}

void RemoteFilePreviewDialog::loadContent(const QByteArray &data)
{
    installBytes(data);
    setBusy(false);
}

std::optional<QByteArray> RemoteFilePreviewDialog::encodedContent()
{
    if (!isModified())
        return m_baseline;
    if (!m_format.newline) {
        bool ok = false;
        const QString choice = QInputDialog::getItem(this, QStringLiteral("Окончания строк"),
                                                     QStringLiteral("В файле смешанные окончания строк. Выберите единый формат:"),
                                                     {QStringLiteral("LF"), QStringLiteral("CRLF"), QStringLiteral("CR")}, 0, false, &ok);
        if (!ok)
            return std::nullopt;
        m_format.newline = choice == QLatin1String("CRLF") ? QStringLiteral("\r\n")
                           : choice == QLatin1String("CR") ? QStringLiteral("\r")
                                                           : QStringLiteral("\n");
        updateWindowTitle();
    }
    QString error;
    std::optional<QByteArray> data = m_format.encode(content(), &error);
    if (data && data->size() > MaxRemoteTextBytes) {
        data.reset();
        error = QStringLiteral("Файл превышает 10 МБ");
    }
    if (!data)
        QMessageBox::critical(this, QStringLiteral("Ошибка кодирования"), error);
    return data;
}

bool RemoteFilePreviewDialog::saveFile()
{
    if (m_busy || !m_loaded)
        return false;
    const QString path = QFileDialog::getSaveFileName(this, QStringLiteral("Сохранить локальную копию"), m_filename);
    if (path.isEmpty())
        return false;
    const std::optional<QByteArray> data = encodedContent();
    if (!data)
        return false;
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate) || file.write(*data) != data->size()) {
        QMessageBox::critical(this, QStringLiteral("Ошибка сохранения"), file.errorString());
        return false;
    }
    return true;
}

void RemoteFilePreviewDialog::reloadFile()
{
    if (m_busy)
        return;
    if (isModified()
        && QMessageBox::question(this, QStringLiteral("Перечитать файл"),
                                 QStringLiteral("Удалить локальные изменения и загрузить файл с сервера?"),
                                 QMessageBox::Yes | QMessageBox::No, QMessageBox::No)
               != QMessageBox::Yes) {
        m_closePending.reset();
        return;
    }
    m_closePending.reset();
    if (!m_connection || m_remotePath.isEmpty())
        return;
    setBusy(true);
    m_connection->request(QByteArrayLiteral("POST"), m_sessionPath + QStringLiteral("/text/load"),
                          QJsonObject{{QStringLiteral("path"), m_remotePath}}, {}, this, [this](const ApiResult &result) {
                              setBusy(false);
                              const QJsonObject reply = result.object();
                              if (!result.ok || !reply.value(QStringLiteral("ok")).toBool()) {
                                  m_closePending.reset();
                                  QMessageBox::critical(this, QStringLiteral("Ошибка SFTP"),
                                                        result.ok ? reply.value(QStringLiteral("error")).toString() : result.message);
                                  return;
                              }
                              installBytes(QByteArray::fromBase64(reply.value(QStringLiteral("data")).toString().toLatin1()));
                              setBusy(false);
                          });
}

bool RemoteFilePreviewDialog::saveToRemote()
{
    if (m_busy || !m_loaded)
        return false;
    const std::optional<QByteArray> data = encodedContent();
    if (!data) {
        m_closePending.reset();
        return false;
    }
    return startSave(*data, false);
}

bool RemoteFilePreviewDialog::startSave(const QByteArray &data, bool force)
{
    if (m_busy || !m_connection || m_remotePath.isEmpty())
        return false;
    setBusy(true);
    const QJsonObject body{{QStringLiteral("path"), m_remotePath},
                           {QStringLiteral("data"), QString::fromLatin1(data.toBase64())},
                           {QStringLiteral("baseline"), QString::fromLatin1(m_baseline.toBase64())},
                           {QStringLiteral("force"), force}};
    m_connection->request(QByteArrayLiteral("POST"), m_sessionPath + QStringLiteral("/text/save"), body, {}, this,
                          [this, data, force](const ApiResult &result) {
                              setBusy(false);
                              if (!result.ok) {
                                  m_closePending.reset();
                                  QMessageBox::critical(this, QStringLiteral("Ошибка SFTP"), result.message);
                                  return;
                              }
                              onSaved(data, result.object(), force);
                          });
    return true;
}

void RemoteFilePreviewDialog::onSaved(const QByteArray &data, const QJsonObject &reply, bool)
{
    if (!reply.value(QStringLiteral("ok")).toBool()) {
        m_closePending.reset();
        QMessageBox::critical(this, QStringLiteral("Ошибка SFTP"), reply.value(QStringLiteral("error")).toString());
        return;
    }
    if (reply.value(QStringLiteral("result")).toString() == QLatin1String("conflict")) {
        QMessageBox box(this);
        box.setWindowTitle(QStringLiteral("Конфликт файла"));
        box.setText(reply.value(QStringLiteral("message")).toString()
                    + QStringLiteral("\nПроверка не исключает изменений другими процессами во время записи."));
        QPushButton *reload = box.addButton(QStringLiteral("Перезагрузить"), QMessageBox::ActionRole);
        QPushButton *overwrite = box.addButton(QStringLiteral("Перезаписать"), QMessageBox::DestructiveRole);
        QPushButton *cancel = box.addButton(QStringLiteral("Отмена"), QMessageBox::RejectRole);
        box.setDefaultButton(cancel);
        box.exec();
        if (box.clickedButton() == reload)
            reloadFile();
        else if (box.clickedButton() == overwrite)
            startSave(data, true);
        else
            m_closePending.reset();
        return;
    }
    m_baseline = data;
    m_editor->editor()->document()->setModified(false);
    if (m_closePending) {
        const int result = *m_closePending;
        m_closePending.reset();
        QDialog::done(result);
    }
}

bool RemoteFilePreviewDialog::canClose(int result)
{
    if (m_busy)
        return false;
    if (!isModified())
        return true;
    const QMessageBox::StandardButton reply = QMessageBox::question(
        this, QStringLiteral("Несохранённые изменения"), QStringLiteral("Сохранить изменения файла?"),
        QMessageBox::Save | QMessageBox::Discard | QMessageBox::Cancel, QMessageBox::Save);
    if (reply == QMessageBox::Discard)
        return true;
    if (reply == QMessageBox::Save) {
        if (m_connection && !m_remotePath.isEmpty()) {
            m_closePending = result;
            if (!saveToRemote())
                m_closePending.reset();
        } else if (saveFile()) {
            return true;
        }
    }
    return false;
}

void RemoteFilePreviewDialog::done(int result)
{
    if (canClose(result))
        QDialog::done(result);
}

void RemoteFilePreviewDialog::reject()
{
    done(QDialog::Rejected);
}

void RemoteFilePreviewDialog::accept()
{
    done(QDialog::Accepted);
}

void RemoteFilePreviewDialog::closeEvent(QCloseEvent *event)
{
    if (canClose(QDialog::Rejected))
        event->accept();
    else
        event->ignore();
}

} // namespace dno
