#include "ui/main/tray.h"

#include "core/sessionuser.h"
#include "ui/common/icons.h"
#include "ui/common/pending.h"

#include <QAction>
#include <QBuffer>
#include <QCoreApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMenu>
#include <QPixmap>
#include <QProcess>
#include <QProcessEnvironment>
#include <QSystemTrayIcon>
#include <QWidget>

#include <optional>

namespace dno {

namespace {

// Ключи иконок пунктов меню: Открыть, Камеры ЕЦХД, Выход.
const QString OpenIconKey = QStringLiteral("icon");
const QString CamerasIconKey = QStringLiteral("camera");
const QString QuitIconKey = QStringLiteral("menu_exit");

QString pngBase64(const QIcon &icon, int size)
{
    QByteArray png;
    QBuffer buffer(&png);
    buffer.open(QIODevice::WriteOnly);
    icon.pixmap(size, size).save(&buffer, "PNG");
    return QString::fromLatin1(png.toBase64());
}

} // namespace

TrayController::TrayController(QWidget *window, QObject *parent) : QObject(parent), m_window(window)
{
#ifdef Q_OS_UNIX
    // У root значок на рабочем столе пользователя может показать только процесс пользователя.
    if (sessionuser::elevated()) {
        if (startHelper()) {
            sendHelper({{QStringLiteral("cmd"), QStringLiteral("tooltip")}, {QStringLiteral("text"), tooltip()}});
            refreshIcons();
        }
        return;
    }
#endif
    // Меню собирается и без трея (проверка в тестах); к значку оно подключается, если трей есть.
    m_menu = new QMenu(window);
    m_menu->setToolTipsVisible(true);
    m_showAction = m_menu->addAction(icons::icon(OpenIconKey), QStringLiteral("Открыть"));
    m_camerasAction = m_menu->addAction(icons::icon(CamerasIconKey), QStringLiteral("Камеры ЕЦХД"));
    m_menu->addSeparator();
    m_quitAction = m_menu->addAction(icons::icon(QuitIconKey), QStringLiteral("Выход"));
    connect(m_showAction, &QAction::triggered, this, &TrayController::toggleWindow);
    connect(m_quitAction, &QAction::triggered, this, &TrayController::quitRequested);
    connect(m_camerasAction, &QAction::triggered, this, &TrayController::camerasRequested);
    if (!QSystemTrayIcon::isSystemTrayAvailable())
        return;
    m_tray = new QSystemTrayIcon(icons::icon(QStringLiteral("online")), this);
    m_tray->setToolTip(tooltip());
    connect(m_tray, &QSystemTrayIcon::activated, this, [this](QSystemTrayIcon::ActivationReason reason) {
        if (reason == QSystemTrayIcon::Trigger || reason == QSystemTrayIcon::DoubleClick)
            toggleWindow();
    });
    m_tray->setContextMenu(m_menu);
    m_tray->show();
}

TrayController::~TrayController()
{
    if (!m_helper)
        return;
    // Помощник выходит сам, когда stdin закрыт; kill - на случай зависшего.
    m_helper->closeWriteChannel();
    if (!m_helper->waitForFinished(1500)) {
        m_helper->kill();
        m_helper->waitForFinished(500);
    }
}

bool TrayController::isActive() const
{
    if (m_helper)
        return m_helperAvailable && m_helper->state() == QProcess::Running;
    return m_tray && m_tray->isVisible();
}

bool TrayController::startHelper()
{
#ifdef Q_OS_UNIX
    if (!sessionuser::elevated())
        return false;
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    // Без адреса шины libdbus запустила бы для процесса свою, без наблюдателя трея.
    const QString runtime = env.value(QStringLiteral("XDG_RUNTIME_DIR"));
    if (env.value(QStringLiteral("DBUS_SESSION_BUS_ADDRESS")).isEmpty() && !runtime.isEmpty())
        env.insert(QStringLiteral("DBUS_SESSION_BUS_ADDRESS"), QStringLiteral("unix:path=") + runtime + QStringLiteral("/bus"));

    auto *process = new QProcess(this);
    process->setProcessEnvironment(env);
    process->setProcessChannelMode(QProcess::ForwardedErrorChannel);
    // Помощник работает от пользователя сеанса: HOME, USER, группы и uid задаёт общий код.
    sessionuser::runAsUser(*process);
    connect(process, &QProcess::readyReadStandardOutput, this, &TrayController::readHelper);
    connect(process, &QProcess::finished, this, [this] { m_helperAvailable = false; });
    process->start(QCoreApplication::applicationFilePath(), {QStringLiteral("--tray-helper")});
    if (!process->waitForStarted(3000)) {
        delete process;
        return false;
    }
    m_helper = process;
    return true;
#else
    return false;
#endif
}

void TrayController::readHelper()
{
    m_helperBuffer += m_helper->readAllStandardOutput();
    qsizetype end;
    while ((end = m_helperBuffer.indexOf('\n')) >= 0) {
        const QJsonObject message = QJsonDocument::fromJson(m_helperBuffer.left(end)).object();
        m_helperBuffer.remove(0, end + 1);
        const QString event = message.value(QStringLiteral("event")).toString();
        if (event == QLatin1String("ready")) {
            m_helperAvailable = message.value(QStringLiteral("available")).toBool();
            if (!m_helperAvailable)
                m_helper->closeWriteChannel();
        } else if (event == QLatin1String("toggle")) {
            toggleWindow();
        } else if (event == QLatin1String("cameras")) {
            emit camerasRequested();
        } else if (event == QLatin1String("quit")) {
            emit quitRequested();
        }
    }
}

void TrayController::sendHelper(const QJsonObject &message)
{
    if (!m_helper || m_helper->state() != QProcess::Running)
        return;
    m_helper->write(QJsonDocument(message).toJson(QJsonDocument::Compact) + '\n');
}

QString TrayController::tooltip() const
{
    return m_busy ? QStringLiteral("DNO Tool - выполнение заданий") : QStringLiteral("DNO Tool");
}

void TrayController::toggleWindow()
{
    if (m_window->isVisible() && !m_window->isMinimized()) {
        m_window->hide();
    } else {
        m_window->showNormal();
        m_window->raise();
        m_window->activateWindow();
    }
}

void TrayController::setBusy(bool busy)
{
    m_busy = busy;
    refreshIcons();
    if (m_tray)
        m_tray->setToolTip(tooltip());
    sendHelper({{QStringLiteral("cmd"), QStringLiteral("tooltip")}, {QStringLiteral("text"), tooltip()}});
}

void TrayController::refreshIcons()
{
    const QString key = m_busy ? QStringLiteral("busy") : QStringLiteral("online");
    if (m_tray)
        m_tray->setIcon(icons::icon(key));
    // Иконки пунктов меню следуют теме иконок.
    if (m_showAction)
        m_showAction->setIcon(icons::icon(OpenIconKey));
    if (m_camerasAction)
        m_camerasAction->setIcon(icons::icon(CamerasIconKey));
    if (m_quitAction)
        m_quitAction->setIcon(icons::icon(QuitIconKey));
    if (m_helper) {
        // Помощник не знает тем иконок: картинки присылает программа.
        sendHelper({{QStringLiteral("cmd"), QStringLiteral("menuicons")},
                    {QStringLiteral("open"), pngBase64(icons::icon(OpenIconKey), 32)},
                    {QStringLiteral("cameras"), pngBase64(icons::icon(CamerasIconKey), 32)},
                    {QStringLiteral("quit"), pngBase64(icons::icon(QuitIconKey), 32)}});
        sendHelper({{QStringLiteral("cmd"), QStringLiteral("icon")}, {QStringLiteral("png"), pngBase64(icons::icon(key), 64)}});
    }
}

void TrayController::showMessage(const QString &title, const QString &message)
{
    if (m_tray)
        m_tray->showMessage(title, message, QSystemTrayIcon::Information, 2000);
    sendHelper({{QStringLiteral("cmd"), QStringLiteral("message")},
                {QStringLiteral("title"), title},
                {QStringLiteral("text"), message}});
}

} // namespace dno
