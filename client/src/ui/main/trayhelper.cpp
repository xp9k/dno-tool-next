#include "ui/main/trayhelper.h"

#include <QAction>
#include <QApplication>
#include <QByteArray>
#include <QIcon>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMenu>
#include <QPixmap>
#include <QSocketNotifier>
#include <QSystemTrayIcon>

#ifdef Q_OS_UNIX
#include <unistd.h>
#endif

#include <cstdio>

namespace dno {

#ifdef Q_OS_UNIX

namespace {

void emitEvent(const QString &name, bool available = true)
{
    QJsonObject message{{QStringLiteral("event"), name}};
    if (name == QLatin1String("ready"))
        message.insert(QStringLiteral("available"), available);
    const QByteArray line = QJsonDocument(message).toJson(QJsonDocument::Compact) + '\n';
    std::fwrite(line.constData(), 1, static_cast<size_t>(line.size()), stdout);
    std::fflush(stdout);
}

} // namespace

int runTrayHelper()
{
    QSystemTrayIcon *tray = nullptr;
    QString tooltip = QStringLiteral("DNO Tool");
    QByteArray buffer;
    // Пункты меню (Открыть, Камеры ЕЦХД, Выход) и их иконки: картинки приходят до создания значка.
    QAction *menuActions[3] = {nullptr, nullptr, nullptr};
    QPixmap menuIcons[3];
    auto applyMenuIcons = [&menuActions, &menuIcons] {
        for (int i = 0; i < 3; ++i) {
            if (menuActions[i] && !menuIcons[i].isNull())
                menuActions[i]->setIcon(QIcon(menuIcons[i]));
        }
    };

    // Значок создаётся с первой картинкой: пустой значок трей не показывает.
    auto createTray = [&tooltip, &tray, &menuActions, &applyMenuIcons](const QPixmap &pixmap) {
        if (!QSystemTrayIcon::isSystemTrayAvailable()) {
            emitEvent(QStringLiteral("ready"), false);
            QApplication::quit();
            return;
        }
        tray = new QSystemTrayIcon(QIcon(pixmap), qApp);
        tray->setToolTip(tooltip);
        auto *menu = new QMenu();
        menu->setToolTipsVisible(true);
        menuActions[0] = menu->addAction(QStringLiteral("Открыть"));
        menuActions[1] = menu->addAction(QStringLiteral("Камеры ЕЦХД"));
        menu->addSeparator();
        menuActions[2] = menu->addAction(QStringLiteral("Выход"));
        QObject::connect(menuActions[0], &QAction::triggered, qApp, [] { emitEvent(QStringLiteral("toggle")); });
        QObject::connect(menuActions[1], &QAction::triggered, qApp, [] { emitEvent(QStringLiteral("cameras")); });
        QObject::connect(menuActions[2], &QAction::triggered, qApp, [] { emitEvent(QStringLiteral("quit")); });
        applyMenuIcons();
        QObject::connect(tray, &QSystemTrayIcon::activated, qApp, [](QSystemTrayIcon::ActivationReason reason) {
            if (reason == QSystemTrayIcon::Trigger || reason == QSystemTrayIcon::DoubleClick)
                emitEvent(QStringLiteral("toggle"));
        });
        tray->setContextMenu(menu);
        tray->show();
        emitEvent(QStringLiteral("ready"), true);
    };

    auto handle = [&](const QJsonObject &message) {
        const QString command = message.value(QStringLiteral("cmd")).toString();
        if (command == QLatin1String("icon")) {
            QPixmap pixmap;
            pixmap.loadFromData(QByteArray::fromBase64(message.value(QStringLiteral("png")).toString().toLatin1()), "PNG");
            if (tray)
                tray->setIcon(QIcon(pixmap));
            else
                createTray(pixmap);
        } else if (command == QLatin1String("menuicons")) {
            const QString keys[3] = {QStringLiteral("open"), QStringLiteral("cameras"), QStringLiteral("quit")};
            for (int i = 0; i < 3; ++i)
                menuIcons[i].loadFromData(QByteArray::fromBase64(message.value(keys[i]).toString().toLatin1()), "PNG");
            applyMenuIcons();
        } else if (command == QLatin1String("tooltip")) {
            tooltip = message.value(QStringLiteral("text")).toString();
            if (tray)
                tray->setToolTip(tooltip);
        } else if (command == QLatin1String("message") && tray) {
            tray->showMessage(message.value(QStringLiteral("title")).toString(),
                              message.value(QStringLiteral("text")).toString(), QSystemTrayIcon::Information, 2000);
        }
    };

    // Закрытый stdin (программа завершилась) - выход.
    auto *notifier = new QSocketNotifier(STDIN_FILENO, QSocketNotifier::Read, qApp);
    QObject::connect(notifier, &QSocketNotifier::activated, qApp, [&, notifier] {
        char chunk[4096];
        const ssize_t count = ::read(STDIN_FILENO, chunk, sizeof(chunk));
        if (count <= 0) {
            notifier->setEnabled(false);
            QApplication::quit();
            return;
        }
        buffer.append(chunk, static_cast<qsizetype>(count));
        qsizetype end;
        while ((end = buffer.indexOf('\n')) >= 0) {
            const QJsonObject message = QJsonDocument::fromJson(buffer.left(end)).object();
            buffer.remove(0, end + 1);
            handle(message);
        }
    });
    return QApplication::exec();
}

#else

int runTrayHelper()
{
    return 1;
}

#endif

} // namespace dno
