#pragma once

// Интерактивный клиент RFB для окна VNC: сообщения клиента, вход и разбор потока
// сервера на события. Транспортом владеет рабочий поток окна (vncworker.*).
//
// Кодирования: Raw, CopyRect, Zlib, Tight (заливка, JPEG, палитра, градиент) и
// псевдокодирования DesktopSize, ExtendedDesktopSize (раскладка мониторов),
// RichCursor, PointerPos, LastRect, уровни сжатия и качества JPEG, Extended
// Clipboard (текст UTF-8) и уменьшенный кадр от kmsvnc для «живого» клиента
// (расширение миниатюр версии 3 и выше), файлы через буфер обмена kmsvnc (0x444E4F46,
// сообщение 0xC5 в обе стороны, clipfiles.*). Классический обмен текстом
// (ServerCutText/ClientCutText) остаётся для серверов без Extended Clipboard.
//
// Вход: None и классический VNC Auth (первые 8 байт пароля UTF-8). Транспорт не
// шифруется, как и у остальных VNC-клиентов программы.

#include <QByteArray>
#include <QHash>
#include <QList>
#include <QRect>
#include <QString>
#include <QVariant>

#include <memory>
#include <optional>

namespace dno::vnc {

// Кодирования прямоугольников.
constexpr qint32 EncRaw = 0;
constexpr qint32 EncCopyRect = 1;
constexpr qint32 EncZlib = 6;
constexpr qint32 EncTight = 7;
// Псевдокодирования.
constexpr qint32 EncDesktopSize = -223;
constexpr qint32 EncLastRect = -224;
constexpr qint32 EncPointerPos = -232;
constexpr qint32 EncRichCursor = -239;
constexpr qint32 EncExtDesktopSize = -308;
constexpr qint32 EncExtClipboard = -1063131698;  // 0xC0A1E5CE как знаковое 32-битное
constexpr qint32 EncCompressLevel0 = -256;
constexpr qint32 EncQualityLevel0 = -32;
// «Живой» клиент kmsvnc (не псевдокодировка миниатюр 0x444E4F54: с ней старый
// kmsvnc снимал бы окно раз в секунду).
constexpr qint32 EncServerScaling = 0x444E4F4C;
constexpr int ServerScalingVersion = 3;
constexpr quint8 ThumbnailMessage = 0xC4;
// Файлы через буфер обмена kmsvnc: псевдокодировка и сообщение в обе стороны
// (u8 тип, u8 вид, u16 0, u32 длина, данные). Вид 1 - JSON, 2 - u32 номер передачи и байты.
constexpr qint32 EncFiles = 0x444E4F46;
constexpr quint8 FilesMessage = 0xC5;
constexpr quint8 FilesJson = 1;
constexpr quint8 FilesData = 2;
constexpr quint32 MaxFilesMessageBytes = 4 * 1024 * 1024;
// Сообщение Veyon Server в потоке (окно через туннель ядра к Veyon): длина u32 и данные
// (VariantArrayMessage: QUuid функции, qint32 команда, QVariantMap аргументов в QDataStream Qt_5_5).
constexpr quint8 VeyonFeatureMessage = 41;
constexpr quint32 MaxVeyonMessageBytes = 32 * 1024 * 1024;
// Сообщения больше этого разбор пропускает, не передавая окну.
constexpr quint32 MaxVeyonParsedBytes = 1024 * 1024;
// Функции Veyon, сведения которых нужны окну: пользователь сеанса и мониторы.
inline constexpr char VeyonUserInfoUid[] = "79a5e74d-50bd-4aab-8012-0e70dc08cc72";
inline constexpr char VeyonQueryScreensUid[] = "d5bbc486-7bc5-4c36-a9a8-1566c8b0091a";

// Tight: старшие биты управляющего байта.
constexpr int TightFill = 0x08;
constexpr int TightJpeg = 0x09;
constexpr int TightFilterCopy = 0;
constexpr int TightFilterPalette = 1;
constexpr int TightFilterGradient = 2;
constexpr int TightMaxWidth = 2048;
constexpr int TightMinToCompress = 12;

// Флаги Extended Clipboard.
constexpr quint32 CbText = 1u << 0;
constexpr quint32 CbCaps = 1u << 24;
constexpr quint32 CbRequest = 1u << 25;
constexpr quint32 CbPeek = 1u << 26;
constexpr quint32 CbNotify = 1u << 27;
constexpr quint32 CbProvide = 1u << 28;

// Защитные пределы разбора: сервер не должен заставить держать лишнюю память.
constexpr qint64 MaxScreenPixels = 64'000'000;
constexpr int MaxTextBytes = 1'048'576;
constexpr int MaxClipboardBytes = 4 * 1'048'576;
constexpr int MaxCursorSide = 256;
constexpr int MaxScreens = 64;
constexpr int MaxTightLength = 1 << 22;  // предел компактной длины Tight (3 байта по 7 бит)

// Предпочитаемый кодек (первым в SetEncodings).
enum class Codec { Tight, Zlib, Raw };
QString codecKey(Codec codec);
std::optional<Codec> codecFromKey(const QString &key);

// Формат пикселей, который клиент просит у сервера (всегда true colour, little-endian:
// совпадает с раскладкой QImage на x86 и ARM).
struct PixelFormat {
    int bits;
    int depth;
    int redMax;
    int greenMax;
    int blueMax;
    int redShift;
    int greenShift;
    int blueShift;

    int bytesPerPixel() const { return bits / 8; }
    QByteArray pack() const;
};

// BGRX в памяти = QImage::Format_RGB32; RGB565 = QImage::Format_RGB16.
extern const PixelFormat PixelFormat32;
extern const PixelFormat PixelFormat16;

struct ServerInit {
    int width = 0;
    int height = 0;
    QString name;
};

// Событие сервера. Используются поля, нужные виду события.
struct Event {
    enum Type {
        Resize,         // width, height
        Screens,        // screens, для одного экрана также screenId и flags
        RawRect,        // x, y, width, height, data (пиксели в формате клиента)
        FillRect,       // Tight: color 0xRRGGBB
        JpegRect,       // Tight: data (JPEG, декодирует рабочий поток)
        RgbRect,        // Tight: data (RGB888 построчно без выравнивания)
        PaletteRect,    // Tight: bits (1 - строки по байтам, старший бит слева, или 8), data, colors
        ScalingInfo,    // kmsvnc: version, maxDivisor, width, height (полный экран)
        CopyRect,       // x, y, width, height, srcX, srcY
        CursorShape,    // x, y - горячая точка, width, height, data - пиксели, mask
        PointerPos,     // x, y
        UpdateDone,
        Bell,
        ClipboardText,  // text
        ExtClipboard,   // flags, data
        VeyonMessage,   // data - тело сообщения Veyon Server (parseVeyonFeature)
        FilesJson,      // data - JSON сообщения о файлах kmsvnc
        FilesData,      // flags - номер передачи, data - байты файла
    };
    Type type = UpdateDone;
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
    int srcX = 0;
    int srcY = 0;
    int bits = 8;
    int version = 0;
    int maxDivisor = 0;
    quint32 color = 0;
    quint32 flags = 0;
    quint32 screenId = 0;
    QByteArray data;
    QByteArray mask;
    QList<quint32> colors;
    QList<QRect> screens;
    QString text;
};

// --- Сообщения клиента ---------------------------------------------------------------------

// Сообщение Veyon Server: функция, команда и аргументы (ключи - номера аргументов строкой).
struct VeyonFeature {
    QString uid;  // без фигурных скобок, нижний регистр
    int command = 0;
    QVariantMap arguments;
};
std::optional<VeyonFeature> parseVeyonFeature(const QByteArray &payload);

QByteArray msgSetPixelFormat(const PixelFormat &format);
QByteArray msgSetEncodings(const QList<qint32> &encodings);
QByteArray msgUpdateRequest(bool incremental, int x, int y, int width, int height);
QByteArray msgSetDesktopSize(QSize size, quint32 screenId, quint32 flags);
// Размер кадра для «живого» клиента kmsvnc (0x0 - полный размер). Отправлять только
// после ScalingInfo с версией не ниже ServerScalingVersion: чужой сервер на неизвестное
// сообщение закрывает соединение.
QByteArray msgServerScaling(int width, int height);
QByteArray msgKey(quint32 keysym, bool down);
QByteArray msgPointer(int mask, int x, int y);
// Классический ClientCutText: Latin-1, иначе UTF-8 (так понимают многие серверы).
QByteArray msgClientCutText(const QString &text);
QByteArray msgExtClipboard(quint32 flags, const QByteArray &payload = {});
// Сообщения о файлах для kmsvnc (только после его hello: чужой сервер закрыл бы соединение).
QByteArray msgFilesJson(const QByteArray &json);
QByteArray msgFilesData(quint32 transfer, const QByteArray &data);
// Возможности клиента: только текст, все действия.
QByteArray extClipboardCaps();
// Provide: zlib-поток с длиной и текстом UTF-8 (CRLF, завершающий ноль).
QByteArray extClipboardProvide(const QString &text);
// Классический ServerCutText: UTF-8, если корректен, иначе Latin-1.
QString decodeCutText(const QByteArray &data);
// Текст из provide; пусто (nullopt), если текста нет или данные повреждены.
std::optional<QString> parseExtProvide(quint32 flags, const QByteArray &payload);

// Ответ на вызов VNC Auth: DES с ключом из первых 8 байт пароля UTF-8 (биты байтов
// в обратном порядке, как у VNC).
QByteArray vncResponse(const QByteArray &challenge, const QString &password);
// DES одного блока (8 байт), для проверки по эталонным векторам.
QByteArray desEncryptBlock(const QByteArray &key, const QByteArray &block);

// Кодирования клиента.
// cursorShape: форма курсора отдельно (рисует окно, без задержки сети). Без неё
// сервер рисует курсор в кадре: так в режиме просмотра виден курсор хоста.
// quality: уровень JPEG 0-9 для Tight; меньше 0 - Tight без потерь (без JPEG).
// serverScaling: объявить «живого» клиента kmsvnc; чужой сервер и kmsvnc до 0.0.6-12
// псевдокодировку игнорируют, новый отвечает подтверждением (ScalingInfo).
// files: файлы через буфер обмена kmsvnc (EncFiles); kmsvnc отвечает сообщением hello.
QList<qint32> defaultEncodings(int compressLevel, bool cursorShape, Codec codec, int quality, bool serverScaling,
                               bool files = false);

// Обмен Extended Clipboard: что сервер умеет и что отвечать на его сообщения.
class ExtClipboardState
{
public:
    bool enabled = false;
    quint32 serverFlags = 0;
    QHash<quint32, quint32> serverSizes;
    QString localText;

    // Ответы серверу; полученный текст - в text (nullopt, если текста нет).
    QList<QByteArray> onMessage(quint32 flags, const QByteArray &payload, std::optional<QString> *text);
    // Сообщения о новом локальном тексте (notify или сразу provide).
    QList<QByteArray> announce(const QString &text);
};

// Ошибка подключения или протокола; текст безопасен для показа.
struct RfbError {
    QString message;
    bool auth = false;             // сервер требует пароль или отклонил его
    bool passwordMissing = false;  // пароль нужен, а его нет
};

// Обмен до ServerInit: версия, вход, ClientInit (общий доступ) и ServerInit.
class RfbHandshake
{
public:
    explicit RfbHandshake(const QString &password);

    enum class Result { NeedMore, Done, Failed };
    Result feed(const QByteArray &data);
    // Байты для отправки серверу, накопленные с прошлого вызова.
    QByteArray takeOutgoing();

    const RfbError &error() const { return m_error; }
    const ServerInit &serverInit() const { return m_init; }
    // Данные сервера после ServerInit (начало потока сообщений).
    QByteArray takeLeftover();

private:
    enum class State {
        Banner, SecurityV3, SecurityCount, SecurityTypes, RefuseLength, RefuseText, Challenge, SecurityResult,
        ResultLength, ResultText, InitHead, InitName, Done, Failed
    };
    Result fail(const QString &message, bool auth = false, bool passwordMissing = false);
    bool take(int size, QByteArray *out);
    QString reasonText(const QByteArray &raw) const;
    void afterSecurity();

    QString m_password;
    QByteArray m_buffer;
    QByteArray m_out;
    State m_state = State::Banner;
    int m_version = 8;
    int m_security = 0;
    int m_pending = 0;
    RfbError m_error;
    ServerInit m_init;
};

class Inflater;

// Разбор сообщений сервера порциями из сокета. Прямоугольник разбирается целиком,
// когда в буфере есть все его байты: неполное сообщение TCP ждёт следующей порции,
// состояние потоков zlib меняется только при разборе всего прямоугольника.
class RfbStreamParser
{
public:
    RfbStreamParser(int width, int height, const PixelFormat &format);
    ~RfbStreamParser();
    RfbStreamParser(const RfbStreamParser &) = delete;
    RfbStreamParser &operator=(const RfbStreamParser &) = delete;

    // Добавить данные и разобрать всё, что можно. false - ошибка протокола (error()).
    bool feed(const QByteArray &data, QList<Event> *events);
    const QString &error() const { return m_error; }
    int width() const { return m_width; }
    int height() const { return m_height; }

private:
    enum class State { MessageType, Update, RectHeader, RectBody, ColourMap, CutText, Skip };
    enum class Step { Done, NeedMore, Failed };

    bool fail(const QString &message);
    Step parseMessageType();
    Step parseRect();
    Step parseTight();
    bool resize(int width, int height);
    bool checkBounds(int x, int y, int w, int h);
    quint32 rgb(const char *pixel) const;
    int tightPixelSize() const { return m_tpixel ? 3 : m_bpp; }
    QByteArray ungradient(const QByteArray &data, int w, int h) const;
    void finishUpdate();
    void emitEvent(Event event) { m_events->append(std::move(event)); }

    int m_width;
    int m_height;
    PixelFormat m_format;
    int m_bpp;
    bool m_tpixel;
    std::unique_ptr<Inflater> m_zlib;
    std::unique_ptr<Inflater> m_tight[4];
    QByteArray m_buffer;
    int m_pos = 0;
    State m_state = State::MessageType;
    qint64 m_skip = 0;
    int m_rectsLeft = 0;
    int m_pixelRects = 0;
    int m_infoRects = 0;
    int m_rx = 0, m_ry = 0, m_rw = 0, m_rh = 0;
    qint32 m_encoding = 0;
    QList<Event> *m_events = nullptr;
    QString m_error;
};

} // namespace dno::vnc
