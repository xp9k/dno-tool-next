#include "ui/vnc/vncviewerpanel.h"

#include "ui/common/icons.h"
#include "ui/main/toolbars.h"

#include <QAction>
#include <QActionGroup>
#include <QApplication>
#include <QButtonGroup>
#include <QCursor>
#include <QEasingCurve>
#include <QHBoxLayout>
#include <QLabel>
#include <QLayout>
#include <QMenu>
#include <QMouseEvent>
#include <QPropertyAnimation>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>

namespace dno {

namespace {

const char *kStyle = R"(
#vncPanel {
    background: palette(window);
    border: 1px solid palette(mid);
    border-top: none;
    border-bottom-left-radius: 10px;
    border-bottom-right-radius: 10px;
}
#vncPanel QToolButton {
    border: 1px solid transparent;
    border-radius: 6px;
    padding: 3px 6px;
}
#vncPanel QToolButton:hover { background: palette(midlight); border-color: palette(mid); }
#vncPanel QToolButton:checked { background: palette(highlight); color: palette(highlighted-text); }
#vncPanel QToolButton::menu-indicator { image: none; width: 0; }
#vncPanel #vncSeparator { background: palette(mid); }
#vncHandle {
    background: palette(window);
    border: 1px solid palette(mid);
    border-top: none;
    border-bottom-left-radius: 7px;
    border-bottom-right-radius: 7px;
    padding: 0 6px 1px 6px;
}
)";

QFrame *separator()
{
    auto *line = new QFrame;
    line->setObjectName(QStringLiteral("vncSeparator"));
    line->setFixedWidth(1);
    line->setMinimumHeight(36);
    return line;
}

// Качество JPEG для Tight (как пресеты RustDesk); -1 - без потерь.
const QList<QPair<QString, int>> &qualityPresets()
{
    static const QList<QPair<QString, int>> presets{
        {QStringLiteral("Лучшее качество"), 9},
        {QStringLiteral("Сбалансированное"), 6},
        {QStringLiteral("Быстрый отклик"), 2},
        {QStringLiteral("Без потерь"), -1},
    };
    return presets;
}

const QList<QPair<QString, QString>> &codecChoices()
{
    static const QList<QPair<QString, QString>> choices{
        {QStringLiteral("Tight - JPEG и сжатие без потерь"), QStringLiteral("tight")},
        {QStringLiteral("Zlib - без потерь, трафик больше"), QStringLiteral("zlib")},
        {QStringLiteral("Без сжатия - только для быстрой локальной сети"), QStringLiteral("raw")},
    };
    return choices;
}

QString codecName(const QString &codec)
{
    if (codec == QLatin1String("tight"))
        return QStringLiteral("Tight");
    if (codec == QLatin1String("zlib"))
        return QStringLiteral("Zlib");
    if (codec == QLatin1String("raw"))
        return QStringLiteral("без сжатия");
    return codec;
}

const QList<QPair<QString, int>> &fpsChoices()
{
    static const QList<QPair<QString, int>> choices{
        {QStringLiteral("Без ограничения"), 0},
        {QStringLiteral("30 кадров/с"), 30},
        {QStringLiteral("15 кадров/с"), 15},
        {QStringLiteral("5 кадров/с"), 5},
    };
    return choices;
}

} // namespace

VncControlPanel::VncControlPanel(QWidget *container) : QFrame(container), m_container(container)
{
    setObjectName(QStringLiteral("vncPanel"));
    setStyleSheet(QString::fromUtf8(kStyle));
    setAutoFillBackground(true);
    build();

    m_handle = new QToolButton(container);
    m_handle->setObjectName(QStringLiteral("vncHandle"));
    m_handle->setStyleSheet(QString::fromUtf8(kStyle));
    m_handle->setText(QStringLiteral("▾ VNC"));
    m_handle->setToolTip(QStringLiteral("Щелчок: открыть меню. Перетаскивание: переместить вдоль верхней кромки"));
    m_handle->setFocusPolicy(Qt::NoFocus);
    m_handle->setCursor(Qt::PointingHandCursor);
    connect(m_handle, &QToolButton::clicked, this, [this] {
        if (!m_suppressHandleClick)
            showPanel();
    });
    m_handle->installEventFilter(this);
    installEventFilter(this);
    m_handle->adjustSize();

    m_animation = new QPropertyAnimation(this, "pos", this);
    m_animation->setDuration(AnimationMs);
    m_animation->setEasingCurve(QEasingCurve::OutCubic);
    connect(m_animation, &QPropertyAnimation::finished, this, &VncControlPanel::onAnimationFinished);

    m_poll = new QTimer(this);
    m_poll->setInterval(PollMs);
    connect(m_poll, &QTimer::timeout, this, &VncControlPanel::tick);
    m_poll->start();
    m_intro = new QTimer(this);
    m_intro->setSingleShot(true);

    relayout();
    move(panelX(), 0);
    m_shown = true;
    m_handle->hide();
}

QToolButton *VncControlPanel::button(const QString &iconKey, const QString &text, const QString &tooltip,
                                     bool checkable)
{
    auto *button = new QToolButton;
    button->setIcon(icons::icon(iconKey));
    button->setIconSize(QSize(24, 24));
    button->setText(text);
    button->setToolTip(tooltip);
    button->setCheckable(checkable);
    button->setFocusPolicy(Qt::NoFocus);
    button->setToolButtonStyle(Qt::ToolButtonTextUnderIcon);
    button->setAutoRaise(true);
    m_buttons.append(button);
    return button;
}

QToolButton *VncControlPanel::menuButton(const QString &iconKey, const QString &text, const QString &tooltip,
                                         QMenu *menu)
{
    QToolButton *result = button(iconKey, text + QStringLiteral(" ▾"), tooltip);
    result->setMenu(menu);
    result->setPopupMode(QToolButton::InstantPopup);
    return result;
}

void VncControlPanel::build()
{
    auto *layout = new QHBoxLayout(this);
    layout->setContentsMargins(10, 4, 8, 6);
    layout->setSpacing(2);

    auto *info = new QVBoxLayout;
    info->setSpacing(0);
    m_titleLabel = new QLabel;
    QFont font = m_titleLabel->font();
    font.setBold(true);
    m_titleLabel->setFont(font);
    // Сведения о вошедшем пользователе собирает служба сведений о хостах в ядре.
    m_userLabel = new QLabel(QStringLiteral("Пользователь: получение сведений…"));
    m_userLabel->setTextFormat(Qt::PlainText);
    m_titleLabel->setTextFormat(Qt::PlainText);
    QFont small = m_userLabel->font();
    small.setPointSizeF(qMax(7.0, small.pointSizeF() * 0.9));
    m_userLabel->setFont(small);
    info->addWidget(m_titleLabel);
    info->addWidget(m_userLabel);
    m_infoWidget = new QWidget;
    m_infoWidget->setLayout(info);
    m_infoWidget->setMinimumWidth(150);
    m_infoWidget->setMaximumWidth(InfoUserMaxWidth);
    for (QWidget *widget : {m_infoWidget, static_cast<QWidget *>(m_titleLabel), static_cast<QWidget *>(m_userLabel)})
        widget->installEventFilter(this);
    layout->addWidget(m_infoWidget);
    layout->addWidget(separator());

    // Режим: две взаимоисключающие кнопки понятнее одного переключателя.
    m_viewButton = button(QStringLiteral("menu_veyon_view"), QStringLiteral("Просмотр"),
                          QStringLiteral("Только смотреть: мышь и клавиатура не передаются"), true);
    m_controlButton = button(QStringLiteral("menu_veyon_control"), QStringLiteral("Управление"),
                             QStringLiteral("Управлять мышью и клавиатурой"), true);
    m_modeGroup = new QButtonGroup(this);
    m_modeGroup->setExclusive(true);
    m_modeGroup->addButton(m_viewButton);
    m_modeGroup->addButton(m_controlButton);
    connect(m_viewButton, &QToolButton::clicked, this, [this] { emit modeChanged(false); });
    connect(m_controlButton, &QToolButton::clicked, this, [this] { emit modeChanged(true); });
    layout->addWidget(m_viewButton);
    layout->addWidget(m_controlButton);
    layout->addWidget(separator());

    m_screenMenu = new QMenu(this);
    m_screenGroup = new QActionGroup(this);
    m_screenButton = menuButton(QStringLiteral("info_computer"), QStringLiteral("Экран"),
                                QStringLiteral("Какой монитор удалённого компьютера показывать"), m_screenMenu);
    layout->addWidget(m_screenButton);

    auto *scaleMenu = new QMenu(this);
    auto *scaleGroup = new QActionGroup(this);
    m_fitAction = new QAction(QStringLiteral("Вписать в окно"), this);
    m_actualAction = new QAction(QStringLiteral("Исходный размер (1:1), с прокруткой"), this);
    for (QAction *action : {m_fitAction, m_actualAction}) {
        action->setCheckable(true);
        scaleGroup->addAction(action);
        scaleMenu->addAction(action);
        const bool fit = action == m_fitAction;
        connect(action, &QAction::triggered, this, [this, fit] { emit fitChanged(fit); });
    }
    m_scaleButton = menuButton(QStringLiteral("ve_fit_project"), QStringLiteral("Масштаб"),
                               QStringLiteral("Вписать экран в окно или показать в исходном размере"), scaleMenu);
    layout->addWidget(m_scaleButton);

    auto *keysMenu = new QMenu(this);
    for (const vnc::KeyCombo &combo : vnc::keyCombos()) {
        QAction *action = keysMenu->addAction(combo.label);
        const QList<quint32> keysyms = combo.keysyms;
        connect(action, &QAction::triggered, this, [this, keysyms] { emit comboRequested(keysyms); });
    }
    m_keysButton = menuButton(QStringLiteral("veyon_unlock_input"), QStringLiteral("Клавиши"),
                              QStringLiteral("Отправить сочетание клавиш, которое этот компьютер перехватывает сам"),
                              keysMenu);
    layout->addWidget(m_keysButton);

    m_clipboardButton = button(QStringLiteral("menu_sync"), QStringLiteral("Буфер обмена"),
                               QStringLiteral("Общий буфер обмена с удалённым компьютером (текст)"), true);
    connect(m_clipboardButton, &QToolButton::toggled, this, &VncControlPanel::clipboardToggled);
    layout->addWidget(m_clipboardButton);

    m_screenshotButton =
        button(QStringLiteral("camera"), QStringLiteral("Снимок"), QStringLiteral("Сохранить снимок экрана в файл"));
    connect(m_screenshotButton, &QToolButton::clicked, this, &VncControlPanel::screenshotRequested);
    layout->addWidget(m_screenshotButton);

    m_fullscreenButton = button(QStringLiteral("camera_view_1"), QStringLiteral("Во весь экран"),
                                QStringLiteral("Развернуть окно на весь экран"), true);
    connect(m_fullscreenButton, &QToolButton::toggled, this, [this](bool checked) {
        updateFullscreenText();
        emit fullscreenToggled(checked);
    });
    layout->addWidget(m_fullscreenButton);
    layout->addWidget(separator());

    // Функции Veyon этого хоста - те же, что в подменю «Veyon» хоста; видна только у источника Veyon.
    m_veyonMenu = new QMenu(this);
    const auto groups = veyonFeatureGroups();
    for (const auto &group : groups) {
        if (!m_veyonMenu->isEmpty())
            m_veyonMenu->addSeparator();
        for (const auto &feature : group) {
            QAction *action = m_veyonMenu->addAction(icons::icon(feature.iconKey), veyonFeatureMenuText(feature));
            action->setData(feature.token);
            const QString token = feature.token;
            connect(action, &QAction::triggered, this, [this, token] { emit featureRequested(token); });
        }
    }
    m_veyonButton = menuButton(QStringLiteral("menu_veyon"), QStringLiteral("Veyon"),
                               QStringLiteral("Функции Veyon для этого компьютера: блокировка, вход, сообщение"),
                               m_veyonMenu);
    m_veyonSeparator = separator();
    m_veyonButton->setVisible(false);
    m_veyonSeparator->setVisible(false);
    layout->addWidget(m_veyonButton);
    layout->addWidget(m_veyonSeparator);

    auto *settingsMenu = new QMenu(this);
    settingsMenu->addSection(QStringLiteral("Ввод с клавиатуры"));
    auto *keyboardGroup = new QActionGroup(this);
    m_physicalAction = new QAction(QStringLiteral("По клавишам - раскладка удалённого компьютера"), this);
    m_symbolAction = new QAction(QStringLiteral("По символам - раскладка этого компьютера"), this);
    for (QAction *action : {m_physicalAction, m_symbolAction}) {
        action->setCheckable(true);
        keyboardGroup->addAction(action);
        settingsMenu->addAction(action);
        const vnc::KeyboardMode mode =
            action == m_symbolAction ? vnc::KeyboardMode::Symbol : vnc::KeyboardMode::Physical;
        connect(action, &QAction::triggered, this, [this, mode] { emit keyboardModeChanged(mode); });
    }
    buildImageMenu();
    layout->addWidget(m_imageButton);
    m_settingsButton = menuButton(QStringLiteral("menu_settings"), QStringLiteral("Настройки"),
                                  QStringLiteral("Раскладка клавиатуры"), settingsMenu);
    layout->addWidget(m_settingsButton);

    m_reconnectButton =
        button(QStringLiteral("menu_refresh"), QStringLiteral("Переподключить"), QStringLiteral("Подключиться заново"));
    connect(m_reconnectButton, &QToolButton::clicked, this, &VncControlPanel::reconnectRequested);
    layout->addWidget(m_reconnectButton);

    m_pinButton = button(QStringLiteral("menu_list_toolbar"), QStringLiteral("Закрепить"),
                         QStringLiteral("Не прятать панель"), true);
    connect(m_pinButton, &QToolButton::toggled, this, [this](bool checked) {
        if (checked)
            showPanel();
    });
    layout->addWidget(m_pinButton);

    m_closeButton = button(QStringLiteral("menu_abort"), QStringLiteral("Закрыть"), QStringLiteral("Закрыть окно"));
    connect(m_closeButton, &QToolButton::clicked, this, &VncControlPanel::closeRequested);
    layout->addWidget(m_closeButton);
}

QAction *VncControlPanel::choice(QMenu *menu, QActionGroup *group, const QString &label)
{
    auto *action = new QAction(label, this);
    action->setCheckable(true);
    group->addAction(action);
    menu->addAction(action);
    return action;
}

void VncControlPanel::buildImageMenu()
{
    // Качество, кодек, разрешение, частота кадров и цвет - как в RustDesk.
    auto *menu = new QMenu(this);
    menu->setToolTipsVisible(true);
    auto choiceMenu = [this, menu](const QString &title, QActionGroup **group) {
        QMenu *sub = menu->addMenu(title);
        sub->setToolTipsVisible(true);
        *group = new QActionGroup(this);
        (*group)->setExclusive(true);
        return sub;
    };

    QActionGroup *group = nullptr;
    m_qualityMenu = choiceMenu(QStringLiteral("Качество"), &group);
    for (const auto &[label, value] : qualityPresets()) {
        QAction *action = choice(m_qualityMenu, group, label);
        const int quality = value;
        connect(action, &QAction::triggered, this, [this, quality] { emit qualityChanged(quality); });
        m_qualityActions.insert(value, action);
    }
    QMenu *custom = m_qualityMenu->addMenu(QStringLiteral("Своё качество JPEG"));
    for (int level = 9; level >= 0; --level) {
        QString label = QString::number(level);
        if (level == 9)
            label += QStringLiteral(" - лучше");
        else if (level == 0)
            label += QStringLiteral(" - меньше трафика");
        QAction *action = choice(custom, group, label);
        connect(action, &QAction::triggered, this, [this, level] { emit qualityChanged(level); });
        m_customQualityActions.insert(level, action);
    }

    m_codecMenu = choiceMenu(QStringLiteral("Кодек"), &group);
    for (const auto &[label, value] : codecChoices()) {
        QAction *action = choice(m_codecMenu, group, label);
        const QString codec = value;
        connect(action, &QAction::triggered, this, [this, codec] { emit codecChanged(codec); });
        m_codecActions.insert(value, action);
    }

    m_resolutionMenu = choiceMenu(QStringLiteral("Разрешение"), &m_resolutionGroup);
    setResolutionChoices({}, std::nullopt);

    m_fpsMenu = choiceMenu(QStringLiteral("Частота кадров"), &group);
    for (const auto &[label, value] : fpsChoices()) {
        QAction *action = choice(m_fpsMenu, group, label);
        const int fps = value;
        connect(action, &QAction::triggered, this, [this, fps] { emit fpsChanged(fps); });
        m_fpsActions.insert(value, action);
    }

    m_colorMenu = choiceMenu(QStringLiteral("Цвет"), &group);
    m_fullColorAction = choice(m_colorMenu, group, QStringLiteral("Полный цвет"));
    connect(m_fullColorAction, &QAction::triggered, this, [this] { emit lowColorChanged(false); });
    m_lowColorAction = choice(m_colorMenu, group, QStringLiteral("Экономия трафика (16 бит)"));
    connect(m_lowColorAction, &QAction::triggered, this, [this] { emit lowColorChanged(true); });
    m_imageButton = menuButton(QStringLiteral("menu_veyon_view"), QStringLiteral("Изображение"),
                               QStringLiteral("Качество, кодек, разрешение и частота кадров"), menu);
}

// --- Состояние кнопок -----------------------------------------------------------------------

void VncControlPanel::setTitle(const QString &text)
{
    m_titleLabel->setText(text);
}

void VncControlPanel::setStatus(const QString &text, State state)
{
    Q_UNUSED(text)
    if (state != State::Connected) {
        m_sticky = true;
        showPanel();
    } else if (m_sticky) {
        // Подключились: показать панель ещё немного и дать ей спрятаться.
        m_sticky = false;
        showPanel();
        m_intro->start(IntroMs);
    }
    relayout();
}

void VncControlPanel::setUser(const QString &login, const QString &fullName, const QString &loginTime)
{
    const QString name =
        !fullName.isEmpty() && fullName != login ? QStringLiteral("%1 (%2)").arg(login, fullName) : login;
    const QString text = QStringLiteral("Пользователь: %1").arg(name.isEmpty() ? QStringLiteral("нет входа") : name);
    m_userLabel->setText(text);
    m_userLabel->setToolTip(loginTime.isEmpty() ? text : text + QStringLiteral("\nВремя входа: ") + loginTime);
    relayout();
}

void VncControlPanel::setMode(bool control)
{
    (control ? m_controlButton : m_viewButton)->setChecked(true);
    m_keysButton->setEnabled(control);
}

void VncControlPanel::setVeyonMode(bool veyon)
{
    m_veyon = veyon;
    // Прокси Veyon Server не принимает буфер обмена от клиента: кнопки нет. Остальное окно умеет
    // для обоих источников одинаково.
    m_clipboardButton->setVisible(!veyon);
    m_veyonButton->setVisible(veyon);
    m_veyonSeparator->setVisible(veyon);
    m_handle->setText(veyon ? QStringLiteral("▾ Veyon") : QStringLiteral("▾ VNC"));
    m_handle->adjustSize();
    relayout();
}

void VncControlPanel::setFit(bool fit)
{
    (fit ? m_fitAction : m_actualAction)->setChecked(true);
}

void VncControlPanel::setKeyboardMode(vnc::KeyboardMode mode)
{
    (mode == vnc::KeyboardMode::Symbol ? m_symbolAction : m_physicalAction)->setChecked(true);
}

void VncControlPanel::setLowColor(bool low)
{
    (low ? m_lowColorAction : m_fullColorAction)->setChecked(true);
}

void VncControlPanel::setQuality(int quality)
{
    QAction *action = m_qualityActions.value(quality, nullptr);
    if (!action)
        action = m_customQualityActions.value(quality, nullptr);
    if (action)
        action->setChecked(true);
    QString name;
    for (const auto &[label, value] : qualityPresets()) {
        if (value == quality) {
            name = label;
            break;
        }
    }
    m_qualityMenu->setTitle(QStringLiteral("Качество: %1")
                                .arg(name.isEmpty() ? QStringLiteral("JPEG %1").arg(quality) : name.toLower()));
}

void VncControlPanel::setCodec(const QString &codec)
{
    if (QAction *action = m_codecActions.value(codec, nullptr))
        action->setChecked(true);
    m_codecMenu->setTitle(QStringLiteral("Кодек: %1").arg(codecName(codec)));
    // Качество (JPEG) есть только у Tight.
    const bool tight = codec == QLatin1String("tight");
    m_qualityMenu->setEnabled(tight);
    m_qualityMenu->menuAction()->setToolTip(tight ? QString() : QStringLiteral("Качество JPEG есть только у кодека Tight"));
}

void VncControlPanel::setFps(int fps)
{
    if (QAction *action = m_fpsActions.value(fps, nullptr))
        action->setChecked(true);
    m_fpsMenu->setTitle(QStringLiteral("Частота кадров: ") +
                        (fps ? QStringLiteral("%1 к/с").arg(fps) : QStringLiteral("без ограничения")));
}

void VncControlPanel::setResolutionChoices(const QList<QPair<QString, int>> &choices, std::optional<int> current,
                                           const QString &note)
{
    for (QAction *action : std::as_const(m_resolutionActions))
        m_resolutionGroup->removeAction(action);
    m_resolutionMenu->clear();
    m_resolutionActions.clear();
    if (choices.isEmpty()) {
        QAction *action = m_resolutionMenu->addAction(note.isEmpty() ? QStringLiteral("Исходное") : note);
        action->setEnabled(false);
        if (!note.isEmpty())
            action->setToolTip(QStringLiteral("Сервер VNC этого хоста не умеет уменьшать кадр"));
        m_resolutionMenu->setTitle(QStringLiteral("Разрешение"));
        return;
    }
    for (const auto &[label, value] : choices) {
        QAction *action = choice(m_resolutionMenu, m_resolutionGroup, label);
        const int scale = value;
        connect(action, &QAction::triggered, this, [this, scale] { emit resolutionChanged(scale); });
        m_resolutionActions.insert(value, action);
    }
    if (current)
        setResolution(*current);
}

void VncControlPanel::setResolution(int value)
{
    QAction *action = m_resolutionActions.value(value, nullptr);
    if (!action)
        return;
    action->setChecked(true);
    QString label = action->text();
    label.replace(QStringLiteral(" - "), QStringLiteral(", "));
    m_resolutionMenu->setTitle(QStringLiteral("Разрешение: %1").arg(label));
}

void VncControlPanel::setClipboard(bool enabled)
{
    const QSignalBlocker blocker(m_clipboardButton);
    m_clipboardButton->setChecked(enabled);
}

void VncControlPanel::setFullscreen(bool full)
{
    {
        const QSignalBlocker blocker(m_fullscreenButton);
        m_fullscreenButton->setChecked(full);
    }
    updateFullscreenText();
}

void VncControlPanel::updateFullscreenText()
{
    const bool full = m_fullscreenButton->isChecked();
    const QString text = full ? QStringLiteral("Обычный размер") : QStringLiteral("Во весь экран");
    m_fullscreenButton->setText(m_compact ? QString() : text);
    m_fullscreenButton->setToolTip(full ? QStringLiteral("Вернуть обычное окно")
                                        : QStringLiteral("Развернуть окно на весь экран"));
}

void VncControlPanel::setScreens(const QList<QRect> &screens, const QRect &current)
{
    m_screenMenu->clear();
    for (QAction *action : m_screenGroup->actions())
        m_screenGroup->removeAction(action);
    QList<QPair<QString, QRect>> entries{{QStringLiteral("Все экраны"), QRect()}};
    int number = 1;
    for (const QRect &rect : screens)
        entries.append({QStringLiteral("Экран %1 - %2×%3").arg(number++).arg(rect.width()).arg(rect.height()), rect});
    for (const auto &[text, rect] : entries) {
        auto *action = new QAction(text, this);
        action->setCheckable(true);
        action->setData(rect);
        action->setChecked(rect.isNull() ? current.isNull() : rect == current);
        const QRect target = rect;
        connect(action, &QAction::triggered, this, [this, target] { emit screenSelected(target); });
        m_screenGroup->addAction(action);
        m_screenMenu->addAction(action);
    }
    m_screenButton->setVisible(screens.size() > 1);
    relayout();
}

QList<QAction *> VncControlPanel::screenActions() const
{
    return m_screenGroup->actions();
}

// --- Размещение и показ ------------------------------------------------------------------

void VncControlPanel::relayout()
{
    const int available = qMax(200, m_container->width());
    // Кэш sizeHint элемента раскладки иначе не видит изменения меток.
    m_infoWidget->updateGeometry();
    layout()->invalidate();
    setCompact(false);
    if (sizeHint().width() > available)
        setCompact(true);
    const QSize hint = sizeHint();
    resize(qMin(hint.width(), available), hint.height());
    m_animation->stop();
    move(panelX(), m_shown ? 0 : -height());
    if (!m_shown)
        onAnimationFinished();
    m_handle->move(qRound(x() + (width() - m_handle->width()) / 2.0), 0);
    raise();
    m_handle->raise();
}

int VncControlPanel::panelX() const
{
    const double center = m_anchorX ? *m_anchorX : m_container->width() / 2.0;
    return qRound(qMax(0.0, qMin(center - width() / 2.0, double(m_container->width() - width()))));
}

bool VncControlPanel::eventFilter(QObject *watched, QEvent *event)
{
    const QEvent::Type kind = event->type();
    if (kind == QEvent::MouseButtonPress && static_cast<QMouseEvent *>(event)->button() == Qt::LeftButton) {
        m_dragStart = static_cast<QMouseEvent *>(event)->globalPosition().toPoint();
        m_dragAnchor = x() + width() / 2.0;
        m_dragging = false;
        m_suppressHandleClick = false;
    } else if (kind == QEvent::MouseMove && m_dragStart) {
        const QPoint delta = static_cast<QMouseEvent *>(event)->globalPosition().toPoint() - *m_dragStart;
        if (delta.manhattanLength() >= DragThresholdPx)
            m_dragging = true;
        if (m_dragging) {
            m_anchorX = m_dragAnchor + delta.x();
            relayout();
            m_anchorX = x() + width() / 2.0;
            return true;
        }
    } else if (kind == QEvent::MouseButtonRelease && static_cast<QMouseEvent *>(event)->button() == Qt::LeftButton) {
        const bool dragged = m_dragging;
        m_dragStart.reset();
        m_dragging = false;
        if (dragged) {
            m_suppressHandleClick = true;
            if (watched == m_handle)
                m_handle->setDown(false);
            return true;
        }
    }
    return QFrame::eventFilter(watched, event);
}

void VncControlPanel::setCompact(bool compact)
{
    m_compact = compact;
    const Qt::ToolButtonStyle style = compact ? Qt::ToolButtonIconOnly : Qt::ToolButtonTextUnderIcon;
    for (QToolButton *button : std::as_const(m_buttons))
        button->setToolButtonStyle(style);
    updateFullscreenText();
}

void VncControlPanel::showPanel()
{
    m_awayTicks = 0;
    setVisible(true);
    m_handle->hide();
    raise();
    const bool running = m_animation->state() == QPropertyAnimation::Running;
    if (m_shown && !running && pos() == QPoint(panelX(), 0))
        return;
    m_shown = true;
    animateTo(QPoint(panelX(), 0));
}

void VncControlPanel::hidePanel()
{
    if (!m_shown || m_sticky || m_pinButton->isChecked())
        return;
    m_shown = false;
    animateTo(QPoint(panelX(), -height()));
}

void VncControlPanel::animateTo(const QPoint &point)
{
    m_animation->stop();
    m_animation->setStartValue(pos());
    m_animation->setEndValue(point);
    m_animation->start();
}

void VncControlPanel::onAnimationFinished()
{
    if (!m_shown) {
        setVisible(false);
        m_handle->show();
        m_handle->raise();
    }
}

void VncControlPanel::tick()
{
    QWidget *window = m_container->window();
    if (!window->isVisible() || QApplication::activePopupWidget())
        return;
    const QPoint pos = m_container->mapFromGlobal(QCursor::pos());
    const bool insideWindow = m_container->rect().contains(pos);
    if (!m_shown)
        return;
    if (m_sticky || m_pinButton->isChecked() || m_intro->isActive() || m_dragStart) {
        m_awayTicks = 0;
        return;
    }
    const QRect zone = geometry().adjusted(0, 0, HideMargin, HideMargin);
    if (insideWindow && zone.contains(pos)) {
        m_awayTicks = 0;
        return;
    }
    ++m_awayTicks;
    if (m_awayTicks * PollMs >= HideDelayMs) {
        m_awayTicks = 0;
        hidePanel();
    }
}

} // namespace dno
