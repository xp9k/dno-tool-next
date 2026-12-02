#include "vnc/keymap.h"

#include <QHash>

namespace dno::vnc {

namespace {

const QHash<int, quint32> &specialKeys()
{
    static const QHash<int, quint32> table = [] {
        QHash<int, quint32> map{
            {Qt::Key_Escape, XkEscape},     {Qt::Key_Tab, XkTab},         {Qt::Key_Backtab, XkTab},
            {Qt::Key_Backspace, XkBackspace}, {Qt::Key_Return, 0xFF0D},   {Qt::Key_Enter, 0xFF8D},
            {Qt::Key_Insert, 0xFF63},       {Qt::Key_Delete, XkDelete},   {Qt::Key_Pause, 0xFF13},
            {Qt::Key_Print, XkPrint},       {Qt::Key_SysReq, 0xFF15},     {Qt::Key_Clear, 0xFF0B},
            {Qt::Key_Home, 0xFF50},         {Qt::Key_End, 0xFF57},        {Qt::Key_Left, 0xFF51},
            {Qt::Key_Up, 0xFF52},           {Qt::Key_Right, 0xFF53},      {Qt::Key_Down, 0xFF54},
            {Qt::Key_PageUp, 0xFF55},       {Qt::Key_PageDown, 0xFF56},   {Qt::Key_Shift, XkShiftL},
            {Qt::Key_Control, XkControlL},  {Qt::Key_Meta, XkSuperL},     {Qt::Key_Alt, XkAltL},
            {Qt::Key_AltGr, 0xFE03},        {Qt::Key_CapsLock, 0xFFE5},   {Qt::Key_NumLock, 0xFF7F},
            {Qt::Key_ScrollLock, 0xFF14},   {Qt::Key_Super_L, XkSuperL},  {Qt::Key_Super_R, XkSuperR},
            {Qt::Key_Menu, 0xFF67},         {Qt::Key_Hyper_L, 0xFFED},    {Qt::Key_Hyper_R, 0xFFEE},
            {Qt::Key_Help, 0xFF6A},         {Qt::Key_Space, 0x20},
        };
        for (int n = 0; n < 35; ++n)
            map.insert(Qt::Key_F1 + n, 0xFFBE + quint32(n));
        return map;
    }();
    return table;
}

const QHash<int, quint32> &keypadKeys()
{
    static const QHash<int, quint32> table = [] {
        QHash<int, quint32> map{
            {Qt::Key_Asterisk, 0xFFAA}, {Qt::Key_Plus, 0xFFAB},  {Qt::Key_Minus, 0xFFAD}, {Qt::Key_Period, 0xFFAE},
            {Qt::Key_Comma, 0xFFAE},    {Qt::Key_Slash, 0xFFAF}, {Qt::Key_Enter, 0xFF8D},
        };
        for (int n = 0; n < 10; ++n)
            map.insert(Qt::Key_0 + n, 0xFFB0 + quint32(n));
        return map;
    }();
    return table;
}

// Скан-коды набора 1 = коды evdev для основного блока клавиатуры.
const QHash<int, quint32> &physicalKeys()
{
    static const QHash<int, quint32> table = [] {
        QHash<int, quint32> map{
            {41, '`'}, {12, '-'}, {13, '='}, {26, '['}, {27, ']'}, {39, ';'},
            {40, '\''}, {43, '\\'}, {51, ','}, {52, '.'}, {53, '/'}, {86, '<'},
        };
        const char *digits = "1234567890";
        for (int i = 0; i < 10; ++i)
            map.insert(2 + i, quint32(digits[i]));
        const struct {
            int start;
            const char *row;
        } rows[] = {{16, "qwertyuiop"}, {30, "asdfghjkl"}, {44, "zxcvbnm"}};
        for (const auto &row : rows) {
            for (int i = 0; row.row[i]; ++i)
                map.insert(row.start + i, quint32(row.row[i]));
        }
        return map;
    }();
    return table;
}

// Код KOI8-R русской буквы (0xA3, 0xB3, 0xC0-0xFF) или 0. Таблица своя: кодеков KOI8 у
// Qt без ICU нет.
int koi8Letter(QChar ch)
{
    static const QString lower = QStringLiteral("юабцдефгхийклмнопярстужвьызшэщчъ");
    static const QString upper = QStringLiteral("ЮАБЦДЕФГХИЙКЛМНОПЯРСТУЖВЬЫЗШЭЩЧЪ");
    if (ch == QChar(0x0451))  // ё
        return 0xA3;
    if (ch == QChar(0x0401))  // Ё
        return 0xB3;
    if (const qsizetype index = lower.indexOf(ch); index >= 0)
        return 0xC0 + int(index);
    if (const qsizetype index = upper.indexOf(ch); index >= 0)
        return 0xE0 + int(index);
    return 0;
}

bool isModifierKey(int key)
{
    return key == Qt::Key_Shift || key == Qt::Key_Control || key == Qt::Key_Alt || key == Qt::Key_Meta;
}

// Правые модификаторы по скан-коду: Windows (бит 0x100 - расширенная клавиша)
// и evdev+8 (xcb, wayland).
std::optional<quint32> rightModifier(int code, bool windows)
{
    static const QHash<int, quint32> win{{0x36, XkShiftR}, {0x11D, XkControlR}, {0x138, XkAltR}, {0x15C, XkSuperR}};
    static const QHash<int, quint32> evdev{{54, XkShiftR}, {97, XkControlR}, {100, XkAltR}, {126, XkSuperR}};
    const QHash<int, quint32> &table = windows ? win : evdev;
    const auto it = table.constFind(code);
    if (it == table.constEnd())
        return std::nullopt;
    return it.value();
}

} // namespace

QString keyboardModeKey(KeyboardMode mode)
{
    return mode == KeyboardMode::Symbol ? QStringLiteral("symbol") : QStringLiteral("physical");
}

KeyboardMode keyboardModeFromKey(const QString &key)
{
    return key == QLatin1String("symbol") ? KeyboardMode::Symbol : KeyboardMode::Physical;
}

std::optional<int> physicalCode(quint32 nativeScanCode, const QString &platformName)
{
    if (!nativeScanCode)
        return std::nullopt;
    if (platformName == QLatin1String("windows"))
        return int(nativeScanCode);
    if (platformName == QLatin1String("xcb") || platformName.startsWith(QLatin1String("wayland"))) {
        if (nativeScanCode > 8)
            return int(nativeScanCode) - 8;
        return std::nullopt;
    }
    return std::nullopt;
}

std::optional<quint32> charKeysym(const QString &text)
{
    const QList<uint> codes = text.toUcs4();
    if (codes.size() != 1)
        return std::nullopt;
    const uint code = codes.first();
    if (code < 0x20 || code == 0x7F)
        return std::nullopt;
    if (code <= 0xFF)
        return quint32(code);
    // Буквы кириллицы X11: 0x600 + код KOI8-R (Cyrillic_io 0x6a3 ... Cyrillic_HARDSIGN 0x6ff).
    if (const int koi = koi8Letter(QChar(char16_t(code))); koi)
        return 0x600 + quint32(koi);
    return 0x01000000 + quint32(code);
}

std::optional<quint32> keyToKeysym(int key, const QString &text, Qt::KeyboardModifiers modifiers,
                                   quint32 nativeScanCode, const QString &platformName, KeyboardMode mode)
{
    const std::optional<int> code = physicalCode(nativeScanCode, platformName);
    if (isModifierKey(key) && code) {
        if (const auto right = rightModifier(*code, platformName == QLatin1String("windows")))
            return right;
    }
    if ((modifiers & Qt::KeypadModifier) && keypadKeys().contains(key))
        return keypadKeys().value(key);
    if (specialKeys().contains(key))
        return specialKeys().value(key);
    std::optional<quint32> physical;
    if (code && physicalKeys().contains(*code))
        physical = physicalKeys().value(*code);
    if (mode == KeyboardMode::Physical && physical)
        return physical;
    if (!text.isEmpty()) {
        if (const auto symbol = charKeysym(text))
            return symbol;
    }
    if (physical)
        return physical;
    // Ctrl+буква без текста: латинская буква по коду Qt.
    if (key >= Qt::Key_A && key <= Qt::Key_Z)
        return quint32('a' + key - Qt::Key_A);
    if (key >= 0x20 && key <= 0x7E)
        return quint32(key);
    if (key >= 0xA0 && key <= 0xFF)
        return quint32(key);
    return std::nullopt;
}

const QList<KeyCombo> &keyCombos()
{
    static const QList<KeyCombo> combos{
        {QStringLiteral("Ctrl+Alt+Del"), {XkControlL, XkAltL, XkDelete}},
        {QStringLiteral("Alt+Tab"), {XkAltL, XkTab}},
        {QStringLiteral("Alt+F4"), {XkAltL, XkF4}},
        {QStringLiteral("Ctrl+Esc"), {XkControlL, XkEscape}},
        {QStringLiteral("Win (Super)"), {XkSuperL}},
        {QStringLiteral("Win+Tab"), {XkSuperL, XkTab}},
        {QStringLiteral("Menu"), {XkMenu}},
        {QStringLiteral("Ctrl+Alt+F1"), {XkControlL, XkAltL, XkF1}},
        {QStringLiteral("Print Screen"), {XkPrint}},
        {QStringLiteral("Ctrl+Alt+Backspace"), {XkControlL, XkAltL, XkBackspace}},
    };
    return combos;
}

} // namespace dno::vnc
