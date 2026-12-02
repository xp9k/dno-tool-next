#pragma once

// Перевод нажатий Qt в keysym X11 для RFB KeyEvent.
//
// Два режима ввода печатных клавиш:
// - «по клавишам» (Physical): отправляется keysym латинской раскладки US для
//   физической клавиши, символ определяет текущая раскладка удалённого компьютера.
//   Так работают kmsvnc (uinput) и переключение раскладки на хосте.
// - «по символам» (Symbol): отправляется keysym введённого символа с учётом
//   раскладки оператора.
// Служебные клавиши (стрелки, F1-F12, модификаторы) одинаковы в обоих режимах.

#include <QList>
#include <QString>
#include <Qt>

#include <optional>

namespace dno::vnc {

enum class KeyboardMode { Physical, Symbol };
QString keyboardModeKey(KeyboardMode mode);
KeyboardMode keyboardModeFromKey(const QString &key);

constexpr quint32 XkShiftL = 0xFFE1;
constexpr quint32 XkShiftR = 0xFFE2;
constexpr quint32 XkControlL = 0xFFE3;
constexpr quint32 XkControlR = 0xFFE4;
constexpr quint32 XkAltL = 0xFFE9;
constexpr quint32 XkAltR = 0xFFEA;
constexpr quint32 XkSuperL = 0xFFEB;
constexpr quint32 XkSuperR = 0xFFEC;
constexpr quint32 XkDelete = 0xFFFF;
constexpr quint32 XkTab = 0xFF09;
constexpr quint32 XkEscape = 0xFF1B;
constexpr quint32 XkF4 = 0xFFC1;
constexpr quint32 XkPrint = 0xFF61;
constexpr quint32 XkBackspace = 0xFF08;
constexpr quint32 XkF1 = 0xFFBE;
constexpr quint32 XkMenu = 0xFF67;

// Код физической клавиши (набор 1 / evdev) или nullopt, если платформа его не даёт.
std::optional<int> physicalCode(quint32 nativeScanCode, const QString &platformName);
// keysym символа: Latin-1 напрямую, кириллица - keysym X11, прочее - Unicode.
std::optional<quint32> charKeysym(const QString &text);
// keysym для нажатия; nullopt - клавишу отправлять не нужно.
std::optional<quint32> keyToKeysym(int key, const QString &text, Qt::KeyboardModifiers modifiers,
                                   quint32 nativeScanCode, const QString &platformName, KeyboardMode mode);

// Сочетания для меню окна: подпись и последовательность keysym.
struct KeyCombo {
    QString label;
    QList<quint32> keysyms;
};
const QList<KeyCombo> &keyCombos();

} // namespace dno::vnc
