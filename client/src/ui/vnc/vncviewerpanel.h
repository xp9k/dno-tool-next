#pragma once

// Выезжающая панель окна VNC (как в окне удалённого доступа Veyon).
//
// Панель лежит поверх изображения по центру верхней кромки и обычно спрятана.
// Щелчок по язычку открывает панель, перетаскивание меняет её положение вдоль кромки.
// Уход мыши прячет панель. Кнопка «Закрепить» оставляет её открытой. Пока нет
// соединения, панель не прячется: нужны «Переподключить» и «Закрыть».
//
// Кнопки не берут фокус клавиатуры, поэтому нажатия остаются у удалённого экрана.

#include "vnc/keymap.h"

#include <QFrame>
#include <QHash>
#include <QList>
#include <QPair>
#include <QPoint>
#include <QRect>

#include <optional>

class QAction;
class QActionGroup;
class QButtonGroup;
class QLabel;
class QMenu;
class QPropertyAnimation;
class QTimer;
class QToolButton;

namespace dno {

class VncControlPanel : public QFrame
{
    Q_OBJECT

public:
    enum class State { Connecting, Connected, Error };

    static constexpr int DragThresholdPx = 6;
    static constexpr int InfoUserMaxWidth = 640;
    static constexpr int HideDelayMs = 300;
    static constexpr int HideMargin = 16;
    static constexpr int PollMs = 60;
    static constexpr int AnimationMs = 160;
    static constexpr int IntroMs = 1200;  // после подключения панель ненадолго остаётся видимой

    explicit VncControlPanel(QWidget *container);

    QToolButton *handle() const { return m_handle; }

    void setTitle(const QString &text);
    void setStatus(const QString &text, State state);
    void setUser(const QString &login, const QString &fullName = {}, const QString &loginTime = {});
    void setMode(bool control);
    // Источник Veyon Server: без буфера обмена (прокси Veyon его не пропускает), с кнопкой
    // «Veyon» (функции Veyon для этого хоста: блокировки, вход, сообщение...).
    void setVeyonMode(bool veyon);
    bool veyonMode() const { return m_veyon; }
    void setFit(bool fit);
    void setKeyboardMode(vnc::KeyboardMode mode);
    void setLowColor(bool low);
    void setQuality(int quality);
    void setCodec(const QString &codec);
    void setFps(int fps);
    // Пункты разрешения (подпись, значение); пустой список - сервер не уменьшает кадр.
    void setResolutionChoices(const QList<QPair<QString, int>> &choices, std::optional<int> current,
                              const QString &note = {});
    void setResolution(int value);
    void setClipboard(bool enabled);
    void setFullscreen(bool full);
    // Пункты меню «Экран»; кнопка видна, только если мониторов больше одного.
    void setScreens(const QList<QRect> &screens, const QRect &current);
    QList<QAction *> screenActions() const;
    QMenu *resolutionMenu() const { return m_resolutionMenu; }
    QMenu *qualityMenu() const { return m_qualityMenu; }
    QMenu *codecMenu() const { return m_codecMenu; }
    QMenu *fpsMenu() const { return m_fpsMenu; }
    QToolButton *screenButton() const { return m_screenButton; }
    QToolButton *keysButton() const { return m_keysButton; }
    QToolButton *pinButton() const { return m_pinButton; }
    QToolButton *clipboardButton() const { return m_clipboardButton; }
    QToolButton *veyonButton() const { return m_veyonButton; }
    QMenu *veyonMenu() const { return m_veyonMenu; }
    QLabel *userLabel() const { return m_userLabel; }

    // Подогнать размер под окно; узкое окно - кнопки без подписей.
    void relayout();
    bool isShown() const { return m_shown; }
    void showPanel();
    void hidePanel();

signals:
    void modeChanged(bool control);
    void screenSelected(const QRect &rect);  // пустой - все экраны
    void fitChanged(bool fit);
    void comboRequested(const QList<quint32> &keysyms);
    void clipboardToggled(bool enabled);
    void screenshotRequested();
    void fullscreenToggled(bool checked);
    void keyboardModeChanged(vnc::KeyboardMode mode);
    void lowColorChanged(bool low);
    void qualityChanged(int quality);  // 0-9, меньше 0 - без потерь
    void codecChanged(const QString &codec);
    void resolutionChanged(int scale);  // 0 - авто, иначе делитель экрана
    void fpsChanged(int fps);           // 0 - без ограничения
    void reconnectRequested();
    void closeRequested();
    void featureRequested(const QString &token);  // функция Veyon (lock, message, ...)

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    QToolButton *button(const QString &iconKey, const QString &text, const QString &tooltip, bool checkable = false);
    QToolButton *menuButton(const QString &iconKey, const QString &text, const QString &tooltip, QMenu *menu);
    void build();
    void buildImageMenu();
    QAction *choice(QMenu *menu, QActionGroup *group, const QString &label);
    int panelX() const;
    void setCompact(bool compact);
    void updateFullscreenText();
    void animateTo(const QPoint &point);
    void onAnimationFinished();
    void tick();

    QWidget *m_container;
    bool m_veyon = false;
    bool m_shown = false;
    bool m_sticky = true;  // пока нет соединения - не прятать
    bool m_compact = false;
    QList<QToolButton *> m_buttons;
    std::optional<double> m_anchorX;
    std::optional<QPoint> m_dragStart;
    double m_dragAnchor = 0;
    bool m_dragging = false;
    bool m_suppressHandleClick = false;
    int m_awayTicks = 0;

    QToolButton *m_handle = nullptr;
    QPropertyAnimation *m_animation = nullptr;
    QTimer *m_poll = nullptr;
    QTimer *m_intro = nullptr;
    QWidget *m_infoWidget = nullptr;
    QLabel *m_titleLabel = nullptr;
    QLabel *m_userLabel = nullptr;
    QToolButton *m_viewButton = nullptr;
    QToolButton *m_controlButton = nullptr;
    QButtonGroup *m_modeGroup = nullptr;
    QMenu *m_screenMenu = nullptr;
    QActionGroup *m_screenGroup = nullptr;
    QToolButton *m_screenButton = nullptr;
    QAction *m_fitAction = nullptr;
    QAction *m_actualAction = nullptr;
    QToolButton *m_scaleButton = nullptr;
    QToolButton *m_keysButton = nullptr;
    QToolButton *m_clipboardButton = nullptr;
    QToolButton *m_screenshotButton = nullptr;
    QToolButton *m_fullscreenButton = nullptr;
    QMenu *m_veyonMenu = nullptr;
    QToolButton *m_veyonButton = nullptr;
    QFrame *m_veyonSeparator = nullptr;
    QAction *m_physicalAction = nullptr;
    QAction *m_symbolAction = nullptr;
    QToolButton *m_imageButton = nullptr;
    QToolButton *m_settingsButton = nullptr;
    QToolButton *m_reconnectButton = nullptr;
    QToolButton *m_pinButton = nullptr;
    QToolButton *m_closeButton = nullptr;

    QMenu *m_qualityMenu = nullptr;
    QHash<int, QAction *> m_qualityActions;
    QHash<int, QAction *> m_customQualityActions;
    QMenu *m_codecMenu = nullptr;
    QHash<QString, QAction *> m_codecActions;
    QMenu *m_resolutionMenu = nullptr;
    QActionGroup *m_resolutionGroup = nullptr;
    QHash<int, QAction *> m_resolutionActions;
    QMenu *m_fpsMenu = nullptr;
    QHash<int, QAction *> m_fpsActions;
    QMenu *m_colorMenu = nullptr;
    QAction *m_fullColorAction = nullptr;
    QAction *m_lowColorAction = nullptr;
};

} // namespace dno
