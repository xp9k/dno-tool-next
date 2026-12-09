#include "ui/main/toolbars.h"

#include "ui/common/icons.h"

#include <QAction>
#include <QChildEvent>
#include <QEvent>
#include <QHash>
#include <QLabel>
#include <QLayout>
#include <QMenu>
#include <QSlider>
#include <QTimer>
#include <QToolButton>

namespace dno {

namespace {

// Стиль тулбаров: размеры и плоская подсветка состояний из ролей палитры.
const char *ToolbarQss =
    "QToolBar { border: none; background: transparent; padding: 0; }"
    "QToolBar::separator { width: 1px; margin: 8px 4px; }"
    "QToolButton { padding: 0; margin: 0; border: 1px solid transparent; border-radius: 4px; "
    "min-width: 32px; max-width: 32px; min-height: 32px; max-height: 32px; }"
    "QToolButton:hover { background: palette(midlight); border: 1px solid palette(mid); }"
    "QToolButton:pressed { background: palette(midlight); border: 1px solid palette(highlight); }"
    "QToolButton:checked { background: palette(midlight); border: 1px solid palette(highlight); }"
    "QToolButton:checked:hover { background: palette(midlight); border: 1px solid palette(highlight); }"
    "QToolButton:disabled { background: transparent; border: 1px solid transparent; }";

} // namespace

QString toolbarQss()
{
    return QLatin1String(ToolbarQss);
}

// --- BaseToolbar ---------------------------------------------------------------

BaseToolbar::BaseToolbar(QWidget *parent) : QToolBar(parent)
{
    setMovable(false);
    setFloatable(false);
    QToolBar::setIconSize(QSize(32, 32));
    setToolButtonStyle(Qt::ToolButtonIconOnly);
    setFixedHeight(36);
    layout()->setContentsMargins(6, 0, 6, 0);
    layout()->setSpacing(2);
    setStyleSheet(QLatin1String(ToolbarQss));
}

QToolButton *BaseToolbar::addLabeledAction(QAction *action)
{
    auto *button = new QToolButton;
    button->setDefaultAction(action);
    button->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    button->setStyleSheet(QStringLiteral("QToolButton { max-width: 1000px; padding: 0 6px; }"));
    button->setIconSize(iconSize());
    button->setAutoRaise(true);
    connect(this, &QToolBar::iconSizeChanged, button, &QToolButton::setIconSize);
    addWidget(button);
    return button;
}

QAction *BaseToolbar::addIconAction(const QString &text, const QString &iconKey, const QString &tip, bool toggle)
{
    auto *action = new QAction(toggle ? icons::toggleIcon(iconKey) : icons::icon(iconKey), text, this);
    action->setCheckable(toggle);
    action->setToolTip(tip);
    action->setProperty("dnoIconKey", iconKey);
    action->setProperty("dnoToggle", toggle);
    addAction(action);
    return action;
}

bool BaseToolbar::event(QEvent *event)
{
    // Смена темы: перекрасить точки уже созданной кнопки переполнения.
    const QEvent::Type type = event->type();
    if (type == QEvent::PaletteChange || type == QEvent::StyleChange || type == QEvent::ApplicationPaletteChange)
        refreshExtButton();
    return QToolBar::event(event);
}

void BaseToolbar::childEvent(QChildEvent *event)
{
    QToolBar::childEvent(event);
    // Служебную кнопку переполнения Qt создаёт лениво, имя ставится после добавления.
    // Иконка - после возврата в цикл событий: в том же стеке Qt перезапишет её
    // стрелкой стиля.
    if (event->type() == QEvent::ChildPolished) {
        auto *button = qobject_cast<QToolButton *>(event->child());
        if (button && button->objectName() == QLatin1String("qt_toolbar_ext_button"))
            QTimer::singleShot(0, this, &BaseToolbar::setExtIcon);
    }
}

QToolButton *BaseToolbar::extButton() const
{
    return findChild<QToolButton *>(QStringLiteral("qt_toolbar_ext_button"));
}

void BaseToolbar::refreshExtButton()
{
    // Стрелка стиля на Fusion чёрная и не видна на тёмных темах: «три точки» цветом палитры.
    if (QToolButton *button = extButton())
        button->setIcon(icons::overflowIcon());
}

void BaseToolbar::setExtIcon()
{
    QToolButton *button = extButton();
    if (!button)
        return;
    refreshExtButton();
    if (!m_extFiltering) {
        m_extFiltering = true;
        button->installEventFilter(this);
    }
    fitExtButton(button);
}

bool BaseToolbar::eventFilter(QObject *watched, QEvent *event)
{
    // Qt ставит кнопку частично за правым краем на каждой раскладке.
    if (watched == extButton() &&
        (event->type() == QEvent::Resize || event->type() == QEvent::Move || event->type() == QEvent::Show))
        fitExtButton(static_cast<QToolButton *>(watched));
    return QToolBar::eventFilter(watched, event);
}

void BaseToolbar::fitExtButton(QToolButton *button)
{
    // Центр точек - середина свободной полосы между последней видимой кнопкой и
    // правым краем; без видимых кнопок - у правого края.
    if (button->isHidden() || !button->isVisible())
        return;
    int lastEnd = -1;
    for (QToolButton *other : findChildren<QToolButton *>()) {
        if (other != button && other->objectName() != QLatin1String("qt_toolbar_ext_button") && other->isVisible())
            lastEnd = qMax(lastEnd, other->x() + other->width());
    }
    int x = lastEnd >= 0 ? qRound((lastEnd + width()) / 2.0 - button->width() / 2.0) : width() - button->width();
    x = qMax(0, x);
    if (button->x() != x)
        button->move(x, button->y());
}

// --- DeviceTreeToolbar -----------------------------------------------------------

DeviceTreeToolbar::DeviceTreeToolbar(QWidget *parent) : BaseToolbar(parent)
{
    addFolder = addIconAction(QStringLiteral("Добавить папку"), QStringLiteral("menu_add_folder"),
                              QStringLiteral("Добавить папку"));
    addDevice = addIconAction(QStringLiteral("Добавить устройство"), QStringLiteral("menu_add_device"),
                              QStringLiteral("Добавить устройство"));
    addRange = addIconAction(QStringLiteral("Добавить диапазон IP"), QStringLiteral("menu_add_ip_range"),
                             QStringLiteral("Добавить диапазон IP"));
    sort = addIconAction(QStringLiteral("Сортировать"), QStringLiteral("menu_sort"),
                         QStringLiteral("Сортировать текущую группу"));
    addSeparator();
    expandAll = addIconAction(QStringLiteral("Развернуть всё"), QStringLiteral("toolbar_expand_all"),
                              QStringLiteral("Развернуть всё дерево"));
    collapseAll = addIconAction(QStringLiteral("Свернуть всё"), QStringLiteral("toolbar_collapse_all"),
                                QStringLiteral("Свернуть всё дерево"));
    addSeparator();
    nodes = addIconAction(QStringLiteral("Ноды"), QStringLiteral("toolbar_nodes"),
                          QStringLiteral("Показывать ноды в дереве (первый уровень). "
                                         "Локальная машина - нода «Эта машина»"),
                          true);
}

// --- ViewToolbar -----------------------------------------------------------------

ViewToolbar::ViewToolbar(QWidget *parent) : BaseToolbar(parent)
{
    onlineOnly = addIconAction(QStringLiteral("Только онлайн"), QStringLiteral("toolbar_online_only"),
                               QStringLiteral("Показывать только онлайн-устройства"), true);
    addSeparator();
    thumbnails = addIconAction(QStringLiteral("Миниатюры экранов"), QStringLiteral("toolbar_thumbnails"),
                               QStringLiteral("Показывать миниатюры экранов (вместо иконок)"), true);
    addSeparator();
    thumbnailStyle = addIconAction(QStringLiteral("Одна картинка (без рамки)"),
                                   QStringLiteral("toolbar_thumbnail_style"),
                                   QStringLiteral("Отображение миниатюр: в рамке монитора (выкл) / одна картинка (вкл)"),
                                   true);
    addSeparator();

    hostInfo = new QToolButton(this);
    hostInfo->setIcon(icons::icon(QStringLiteral("toolbar_host_info")));
    hostInfo->setProperty("dnoIconKey", QStringLiteral("toolbar_host_info"));
    hostInfo->setToolTip(QStringLiteral("Информация в тултипе хоста"));
    hostInfo->setPopupMode(QToolButton::InstantPopup);
    hostInfoMenu = new QMenu(hostInfo);
    bool liveStarted = false;
    for (const TooltipField &field : tooltipMenuFields()) {
        if (field.live && !liveStarted) {
            hostInfoMenu->addSeparator();  // граница статика / живые
            liveStarted = true;
        }
        QAction *item = hostInfoMenu->addAction(field.label);
        item->setCheckable(true);
        item->setData(field.key);
    }
    hostInfo->setMenu(hostInfoMenu);
    addWidget(hostInfo);
    addSeparator();

    auto *sizeLabel = new QLabel(QStringLiteral("Размер:"), this);
    addWidget(sizeLabel);
    m_slider = new QSlider(Qt::Horizontal, this);
    m_slider->setRange(32, 512);
    m_slider->setSingleStep(8);
    m_slider->setPageStep(8);
    m_slider->setValue(64);
    m_slider->setFixedWidth(150);
    m_slider->setToolTip(QStringLiteral("Размер миниатюр устройств"));
    addWidget(m_slider);
    m_value = new QLabel(QStringLiteral("64px"), this);
    m_value->setFixedWidth(36);
    addWidget(m_value);

    m_debounce.setSingleShot(true);
    m_debounce.setInterval(50);
    connect(m_slider, &QSlider::valueChanged, this, [this](int value) {
        const int snapped = (value / 8) * 8;
        m_value->setText(QStringLiteral("%1px").arg(snapped));
        m_debounce.start();
    });
    connect(&m_debounce, &QTimer::timeout, this, [this] { emit iconSizeChanged(iconSize()); });
}

int ViewToolbar::iconSize() const
{
    return qBound(32, (m_slider->value() / 8) * 8, 512);
}

void ViewToolbar::setIconSizeValue(int size)
{
    const QSignalBlocker blocker(m_slider);
    m_slider->setValue(qBound(32, size, 512));
    m_value->setText(QStringLiteral("%1px").arg(iconSize()));
}

void ViewToolbar::showEvent(QShowEvent *event)
{
    BaseToolbar::showEvent(event);
    // Фиксированная ширина по содержимому: у панели «Вид» переполнения нет.
    setFixedWidth(sizeHint().width());
}

// --- FeatureToolbar ----------------------------------------------------------------

FeatureToolbar::FeatureToolbar(const QList<QList<Feature>> &groups, QWidget *parent) : BaseToolbar(parent)
{
    bool first = true;
    for (const auto &group : groups) {
        if (!first)
            addSeparator();
        first = false;
        for (const Feature &feature : group) {
            QAction *action = addIconAction(feature.text, feature.iconKey, feature.text);
            const QString token = feature.token;
            connect(action, &QAction::triggered, this, [this, token] { emit featureTriggered(token); });
            m_features.append({token, action});
        }
    }
}

QList<QList<FeatureToolbar::Feature>> veyonFeatureGroups()
{
    using F = FeatureToolbar::Feature;
    return {
        {F{QStringLiteral("lock"), QStringLiteral("veyon_lock"), QStringLiteral("Заблокировать экран")},
         F{QStringLiteral("unlock"), QStringLiteral("veyon_unlock"), QStringLiteral("Разблокировать экран")},
         F{QStringLiteral("lock_input"), QStringLiteral("veyon_lock_input"), QStringLiteral("Заблокировать ввод")},
         F{QStringLiteral("unlock_input"), QStringLiteral("veyon_unlock_input"), QStringLiteral("Разблокировать ввод")}},
        {F{QStringLiteral("login"), QStringLiteral("veyon_login"), QStringLiteral("Вход пользователя (Veyon)")},
         F{QStringLiteral("logoff_webapi"), QStringLiteral("veyon_logoff"), QStringLiteral("Выход пользователя (Veyon)")}},
        {F{QStringLiteral("website"), QStringLiteral("veyon_website"), QStringLiteral("Открыть сайт")},
         F{QStringLiteral("start_app"), QStringLiteral("veyon_start_app"), QStringLiteral("Запустить программу")},
         F{QStringLiteral("message"), QStringLiteral("veyon_message"), QStringLiteral("Отправить сообщение")}},
        {F{QStringLiteral("restart_service"), QStringLiteral("veyon_restart_service"),
           QStringLiteral("Перезагрузить сервис Veyon")}},
    };
}

QString veyonFeatureMenuText(const FeatureToolbar::Feature &feature)
{
    static const QHash<QString, QString> menuText{
        {QStringLiteral("login"), QStringLiteral("Вход пользователя")},
        {QStringLiteral("logoff_webapi"), QStringLiteral("Выход пользователя")},
    };
    return menuText.value(feature.token, feature.text);
}

QList<QList<FeatureToolbar::Feature>> controlFeatureGroups()
{
    using F = FeatureToolbar::Feature;
    return {
        {F{QStringLiteral("ssh_lock"), QStringLiteral("veyon_lock"), QStringLiteral("Заблокировать экран (SSH)")},
         F{QStringLiteral("ssh_unlock"), QStringLiteral("veyon_unlock"), QStringLiteral("Разблокировать экран (SSH)")},
         F{QStringLiteral("ssh_lock_input"), QStringLiteral("veyon_lock_input"), QStringLiteral("Заблокировать ввод (SSH)")},
         F{QStringLiteral("ssh_unlock_input"), QStringLiteral("veyon_unlock_input"),
           QStringLiteral("Разблокировать ввод (SSH)")}},
        {F{QStringLiteral("login_ssh"), QStringLiteral("veyon_login"), QStringLiteral("Вход в систему (SSH)")},
         F{QStringLiteral("logoff"), QStringLiteral("veyon_logoff"), QStringLiteral("Завершить сеанс (SSH)")}},
        {F{QStringLiteral("power_on"), QStringLiteral("veyon_power_on"), QStringLiteral("Включить (Wake-on-LAN)")},
         F{QStringLiteral("reboot"), QStringLiteral("veyon_reboot"), QStringLiteral("Перезагрузить")},
         F{QStringLiteral("powerdown"), QStringLiteral("veyon_powerdown"), QStringLiteral("Выключить питание")}},
    };
}

FeatureToolbar *createVeyonToolbar(QWidget *parent)
{
    return new FeatureToolbar(veyonFeatureGroups(), parent);
}

FeatureToolbar *createControlToolbar(QWidget *parent)
{
    return new FeatureToolbar(controlFeatureGroups(), parent);
}

QList<TooltipField> tooltipMenuFields()
{
    return {
        {QStringLiteral("name"), QStringLiteral("Имя"), false},
        {QStringLiteral("host"), QStringLiteral("Хост"), false},
        {QStringLiteral("port"), QStringLiteral("Порт"), false},
        {QStringLiteral("node"), QStringLiteral("Нода"), false},
        {QStringLiteral("user"), QStringLiteral("Текущий пользователь"), true},
        {QStringLiteral("user_full"), QStringLiteral("Полное имя пользователя"), true},
        {QStringLiteral("hostname"), QStringLiteral("Имя компьютера"), true},
        {QStringLiteral("login_time"), QStringLiteral("Время входа"), true},
        {QStringLiteral("uptime"), QStringLiteral("Время работы системы"), true},
        {QStringLiteral("boot_time"), QStringLiteral("Время загрузки"), true},
        {QStringLiteral("os"), QStringLiteral("Операционная система"), true},
        {QStringLiteral("load"), QStringLiteral("Нагрузка CPU"), true},
        {QStringLiteral("memory"), QStringLiteral("Память"), true},
        {QStringLiteral("sessions"), QStringLiteral("Активных сеансов"), true},
        {QStringLiteral("vnc"), QStringLiteral("VNC-сервер"), true},
    };
}

} // namespace dno
