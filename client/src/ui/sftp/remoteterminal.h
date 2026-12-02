#pragma once

// Встроенный терминал окна «Обмен файлами»: экран VT100/xterm (курсор, стирание,
// прокрутка, история, альтернативный экран, цвета SGR 16/256/truecolor) и вид на
// QTextEdit с вводом прямо в область вывода. Оболочку с PTY держит ядро; вид
// получает её вывод и отправляет ввод через переданные ему функции.

#include <QAction>
#include <QString>
#include <QTextEdit>
#include <QTimer>
#include <QWidget>

#include <deque>
#include <functional>
#include <optional>
#include <set>
#include <vector>

class QLabel;
class QToolButton;

namespace dno {

// Цвет ячейки: нет (по умолчанию), индекс ANSI 0..15, индекс палитры 256, RGB.
struct TermColor {
    enum Kind { None, Ansi, Indexed, Rgb };
    Kind kind = None;
    int value = 0;
    int r = 0, g = 0, b = 0;
    bool operator==(const TermColor &other) const;
};

// Атрибут ячейки: цвета и флаги (1 жирный, 2 курсив, 4 подчёркнутый, 8 инверсия).
struct TermAttr {
    TermColor fg;
    TermColor bg;
    int flags = 0;
    bool operator==(const TermAttr &other) const { return fg == other.fg && bg == other.bg && flags == other.flags; }
    bool isDefault() const { return fg.kind == TermColor::None && bg.kind == TermColor::None && flags == 0; }
};

struct TermCell {
    char32_t ch = U' ';
    TermAttr attr;
};

using TermRow = std::vector<TermCell>;

// Цвет в CSS для палитры 16 цветов; пустая строка - цвет по умолчанию.
QString termColorCss(const TermColor &color, const QStringList &palette);
QStringList ansiPalette16();

// Экран терминала без Qt-виджетов: feed() принимает вывод и меняет состояние;
// response заполняется ответом на запрос позиции курсора (DSR).
class TerminalScreen
{
public:
    TerminalScreen(int rows = 24, int cols = 80);

    void feed(const QString &data);
    void resize(int cols, int rows);
    QString renderText() const;
    QString renderHtml(const QStringList &palette = {}) const;
    QString rowText(int row) const;

    int rows = 24;
    int cols = 80;
    std::vector<TermRow> screen;
    int cursorRow = 0;
    int cursorCol = 0;
    // История: строка без хвостовых пробелов; пустой вектор - пустая строка.
    std::deque<TermRow> scrollback;
    std::optional<QString> response;
    bool beepPending = false;
    bool altActive() const { return m_altActive; }

private:
    enum class State { Normal, Esc, Csi, Osc, OscSt, Charset };

    void processChar(char32_t ch);
    void dispatchCsi(QString buffer, QChar final);
    void applySgr(std::vector<int> parts);
    TermCell blankCell() const;
    void putChar(char32_t ch);
    void linefeed();
    void scrollUp();
    void scrollDown();
    void reverseIndex();
    void clearScreen();
    void enterAlt();
    void exitAlt();
    void clearRow(int row);
    void clearRowPartial(int row, int start, int end);
    QString rowToHtml(const TermRow &row, const QStringList &palette) const;
    TermRow blankRow() const;

    QPair<int, int> m_savedCursor{0, 0};
    int m_scrollTop = 0;
    int m_scrollBottom = 23;
    State m_state = State::Normal;
    QString m_csi;
    QString m_osc;
    bool m_altActive = false;
    std::optional<std::vector<TermRow>> m_savedScreen;
    QPair<int, int> m_savedAltCursor{0, 0};
    TermAttr m_attr;
};

// Связь вида с оболочкой ядра.
struct TerminalBackend {
    // Запуск: колбэк (успех, номер оболочки).
    std::function<void(std::function<void(bool, int)>)> start;
    std::function<void()> stop;
    std::function<void(const QString &)> send;
    std::function<void(int, int)> resize;
};

class TerminalView : public QTextEdit
{
    Q_OBJECT

public:
    explicit TerminalView(QWidget *parent = nullptr);

    void setBackend(TerminalBackend backend) { m_backend = std::move(backend); }
    void start(const QString &initialCwd = QStringLiteral("/"));
    void stop();
    void clearScreen();
    bool running() const { return m_active; }
    TerminalScreen &screen() { return m_screen; }

    // Вывод и завершение оболочки ядра; чужие номера отбрасываются.
    void handleOutput(int terminalId, const QString &data);
    void handleClosed(int terminalId, const QString &message);
    // Связь с ядром потеряна: оболочка считается завершённой.
    void abort(const QString &message);

    void sendCommand(const QString &text);
    void setShellCwd(const QString &path);
    QString shellCwd() const { return m_shellCwd; }
    std::optional<QString> resolveCdTarget(const QString &target) const;
    static QString stripPrompt(const QString &line);
    // Цель команды cd в строке: путь, «-» или пусто (не cd или неоднозначно).
    static std::optional<QString> parseCd(const QString &line);
    void updateSize();
    void renderNow() { render(); }

signals:
    // Enter на строке с командой cd; аргумент - цель (относительная разворачивается позже).
    void commandEntered(const QString &target);

protected:
    bool event(QEvent *event) override;
    void changeEvent(QEvent *event) override;
    void paintEvent(QPaintEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void wheelEvent(QWheelEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;

private:
    QStringList palette16() const;
    void send(const QString &text);
    void scheduleRender();
    void render();
    void placeCursor();
    void onOutput(const QString &data);
    void onClosed(const QString &message);
    void detectCdCommand();
    void paste();

    TerminalBackend m_backend;
    TerminalScreen m_screen;
    // Оболочка запущена (до её завершения), номер текущей и завершённых.
    bool m_active = false;
    int m_terminalId = 0;
    std::set<int> m_finished;
    std::optional<QString> m_pendingStart;
    QPair<int, int> m_lastSize{0, 0};
    bool m_follow = true;
    int m_placedPos = -1;
    QString m_shellCwd = QStringLiteral("/");
    QString m_shellOldpwd = QStringLiteral("/");
    QTimer m_renderTimer;
    bool m_pendingRender = false;
    QString m_lastHtml;
};

// Контейнер терминала: заголовок и кнопка синхронизации каталога с панелью.
class RemoteTerminalWidget : public QWidget
{
    Q_OBJECT

public:
    explicit RemoteTerminalWidget(QWidget *parent = nullptr);

    TerminalView *view() const { return m_view; }
    QLabel *titleLabel() const { return m_title; }
    QToolButton *syncButton() const { return m_sync; }
    QAction *followPanel() const { return m_followPanel; }
    QAction *followTerminal() const { return m_followTerminal; }

    void start(const QString &host, const QString &initialCwd);
    void stop();
    void clear();
    // Перейти в каталог панели: « cd <путь>» с Enter (ведущий пробел - мимо истории).
    void sendCd(const QString &path);
    void updateSize();
    void focusTerminal();

signals:
    void commandEntered(const QString &target);

protected:
    void showEvent(QShowEvent *event) override;

private:
    QLabel *m_title;
    QToolButton *m_sync;
    QAction *m_followPanel;
    QAction *m_followTerminal;
    TerminalView *m_view;
};

// shlex.quote: путь в одинарных кавычках, если в нём есть небезопасные символы.
QString shellQuote(const QString &text);

} // namespace dno
