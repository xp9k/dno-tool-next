#pragma once

#include <QObject>

class QAction;
class QJsonObject;
class QMenu;
class QProcess;
class QSystemTrayIcon;
class QWidget;

namespace dno {

// Системный трей: Открыть (показать/скрыть), Камеры ЕЦХД, Выход (у пунктов иконки темы);
// иконка online, при выполнении заданий busy.
//
// Клиент с правами администратора (Linux, pkexec) не может показать значок сам: демон
// сессионной шины D-Bus пользователя закрывает соединение процессу root, а у самого root
// нет наблюдателя трея. Тогда значок держит процесс-помощник (тот же исполняемый файл с
// --tray-helper), запущенный от пользователя сеанса: ему идут строки JSON в stdin
// (значок, подсказка, сообщение), от него приходят строки JSON из stdout (готов, открыть,
// камеры, выход). Закрытие stdin завершает помощника (runTrayHelper, ui/main/trayhelper.h).
class TrayController : public QObject
{
    Q_OBJECT

public:
    explicit TrayController(QWidget *window, QObject *parent = nullptr);
    ~TrayController() override;

    bool isActive() const;
    void setBusy(bool busy);
    void refreshIcons();
    void showMessage(const QString &title, const QString &message);
    // Меню значка (его действия с иконками темы); без трея и в режиме помощника - nullptr.
    QMenu *menu() const { return m_menu; }

signals:
    void quitRequested();
    void camerasRequested();

private:
    void toggleWindow();
    bool startHelper();
    void readHelper();
    void sendHelper(const QJsonObject &message);
    QString tooltip() const;

    QWidget *m_window;
    QSystemTrayIcon *m_tray = nullptr;
    QMenu *m_menu = nullptr;
    QAction *m_showAction = nullptr;
    QAction *m_camerasAction = nullptr;
    QAction *m_quitAction = nullptr;
    QProcess *m_helper = nullptr;
    QByteArray m_helperBuffer;
    bool m_helperAvailable = false;
    bool m_busy = false;
};

} // namespace dno
