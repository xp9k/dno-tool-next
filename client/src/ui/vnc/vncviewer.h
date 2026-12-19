#pragma once

// Окно VNC: просмотр и управление удалённым экраном без браузера.
//
// Для хостов с x11vnc, kmsvnc и KRFB. Возможности:
// - просмотр и управление (переключается на лету);
// - выбор монитора: раскладка от сервера (ExtendedDesktopSize) или по SSH через ядро;
// - буфер обмена в обе стороны (Extended Clipboard UTF-8, иначе классический), с kmsvnc
//   и файлы с папками: скопированное на хосте окно забирает само, скопированное здесь
//   передаёт на хост по вставке в окне (Ctrl+V, Shift+Insert) или перетаскиванием;
//   ход - плашкой TransferToast на передачу;
// - масштаб «вписать в окно» или исходный размер с прокруткой, полный экран;
// - панель управления открывается по щелчку на перемещаемый язычок и сама прячется,
//   как в окне Veyon (VncControlPanel);
// - ввод по клавишам (раскладка хоста) или по символам (раскладка оператора),
//   сочетания вроде Ctrl+Alt+Del из меню;
// - снимок экрана, экономия трафика (16 бит), переподключение после обрыва.
//
// Соединение держит vnc::VncViewerWorker в своём потоке, окно рисует его кадр под
// блокировкой. Окна живут независимо от главного окна, по одному на хост;
// closeAllVncViewers закрывает их при выходе.

#include "protocol/recovery.h"
#include "ui/common/viewstate.h"
#include "vnc/keymap.h"
#include "vnc/rfb.h"
#include "vnc/vncworker.h"

#include <QElapsedTimer>
#include <QHash>
#include <QImage>
#include <QMainWindow>
#include <QPair>
#include <QPointer>
#include <QRect>
#include <QRectF>
#include <QSize>
#include <QWidget>

#include <functional>
#include <optional>

class QLabel;
class QScrollArea;
class QTimer;

namespace dno {

class CoreConnection;
class TransferToast;
class VncControlPanel;


// Изображение удалённого экрана и перехват мыши и клавиатуры.
class VncView : public QWidget
{
    Q_OBJECT

public:
    explicit VncView(QWidget *parent = nullptr);

    void setWorker(vnc::VncViewerWorker *worker);
    QSize frameSize() const;
    void setScreen(const QRect &rect);  // пустой - весь кадр
    QRect sourceRect() const;
    QSize sizeHint() const override;
    QRect mapFrameRect(const QRect &rect) const;
    void setRemoteCursor(const QImage &image, int hotX, int hotY);
    void resetCursorScale();
    void applyCursor();
    // Отпустить нажатые клавиши и кнопки (потеря фокуса, смена режима).
    void releaseInput();
    void sendCombo(const QList<quint32> &keysyms);
    // Вставка на хосте (Ctrl+V или Shift+Insert): удерживаемый модификатор повторно не нажимается.
    void sendPaste(bool shiftInsert);
    // Ctrl+V или Shift+Insert в окне: true - нажатие забрано (вставка будет после передачи файлов),
    // отпускание этой клавиши хосту тоже не уходит.
    std::function<bool(bool shiftInsert)> pasteInterceptor;

    bool fit = true;
    bool viewOnly = false;
    // Режим просмотра: Tab и Shift+Tab перебирают мониторы (все экраны, первый, второй...).
    bool cycleScreensWithTab = false;

signals:
    void screenCycleRequested(bool forward);
    void viewResized();

public:
    vnc::KeyboardMode keyboardMode = vnc::KeyboardMode::Physical;
    QString message;

protected:
    bool event(QEvent *event) override;
    void paintEvent(QPaintEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;
    void focusOutEvent(QFocusEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseDoubleClickEvent(QMouseEvent *event) override;
    void wheelEvent(QWheelEvent *event) override;

private:
    struct Layout {
        QRect source;
        QRectF target;
        double scale = 0;
    };
    Layout layout() const;
    std::optional<QPoint> toFrame(const QPointF &pos) const;
    bool inputEnabled() const;
    void key(QKeyEvent *event, bool down);
    void sendMouse(QMouseEvent *event);

    QPointer<vnc::VncViewerWorker> m_worker;
    QList<quint32> m_swallowed;
    QRect m_screen;
    int m_buttons = 0;
    std::optional<QPoint> m_lastPoint;
    int m_wheel[2] = {0, 0};
    QList<QPair<quint32, quint32>> m_pressed;  // идентификатор клавиши и keysym в порядке нажатия
    QImage m_cursorImage;
    int m_cursorHotX = 0;
    int m_cursorHotY = 0;
    bool m_cursorKnown = false;
    double m_cursorScale = 0;
    QString m_platform;
};

class HostInfoStore;

class VncViewerWindow : public QMainWindow
{
    Q_OBJECT

public:
    static constexpr int MinResolutionSide = 400;
    static constexpr int ScreenDetectDelayMs = 1500;

    // Подключение без запроса к ядру: адрес, порт и пароль известны окну (проверки окна без ядра).
    struct Direct {
        quint16 port = 0;
        QString password;
    };

    // veyon - экран через Veyon Server хоста (туннель ядра выполняет вход Veyon); direct - адрес host,
    // порт и пароль заданы сразу (без GET /hosts/{iid}/vnc).
    VncViewerWindow(CoreConnection *connection, const QString &iid, const QString &name, const QString &host,
                    bool control, bool veyon = false, const std::optional<Direct> &direct = std::nullopt);
    ~VncViewerWindow() override;

    void setControl(bool control);
    bool isControl() const { return m_control; }
    // Строка «Пользователь»: запрос сведений при открытии, при подключении и раз в минуту.
    void setHostInfo(HostInfoStore *store);
    static constexpr int UserInfoPollMs = 60'000;
    QString iid() const { return m_iid; }
    VncControlPanel *panel() const { return m_panel; }
    VncView *view() const { return m_view; }
    bool isConnected() const { return m_connected; }
    bool isVeyon() const { return m_veyon; }
    QString host() const { return m_host; }
    quint16 port() const { return m_port; }
    bool isDirect() const { return m_direct; }
    // Что сейчас на порту VNC хоста, по имени экрана: консоль DNO Recovery или установщик ISO.
    bool isRecoveryConsole() const { return m_desktopName == recovery::consoleDesktop; }
    bool isRecoveryScreen() const { return isRecoveryConsole() || m_desktopName == recovery::installerDesktop; }
    static QSize recoveryDesktopSize(QSize viewport);
    void manualReconnect();
    QList<QRect> availableScreens() const;
    // Итог функции Veyon поверх изображения (окно может быть во весь экран, строка состояния
    // главного окна не видна). state: busy, ok, error; busy держится до следующего итога.
    void showNotice(const QString &text, const QString &state);
    QLabel *noticeLabel() const { return m_notice; }
    static constexpr int NoticeMs = 5000;
    static constexpr int NoticeBusyMs = 30'000;
    // Файлы с хоста больше этого окно не копирует само: плашка с кнопкой «Скопировать».
    static constexpr qint64 AutoFetchBytes = 512LL * 1024 * 1024;
    // Плашки передач (для тестов): видимые, в порядке появления.
    QList<TransferToast *> transferToasts() const;
    // Ctrl+V или Shift+Insert в окне: файлы буфера этого компьютера, которых ещё нет на хосте,
    // уходят на хост, затем вставка выполняется там. false - файлов для передачи нет, нажатие
    // уходит хосту как обычно. Сами по себе (открытие окна, переход в него) файлы не передаются.
    bool pasteLocalFiles(bool shiftInsert);
    // Файлы, перетащенные в окно: уходят в буфер обмена хоста (вставлять там вручную).
    // Пусто - можно; иначе причина, по которой нельзя.
    QString dropRefusal() const;
    void dropFiles(const QStringList &files);

signals:
    // Функция Veyon из кнопки «Veyon» панели; запускает главное окно.
    void featureRequested(const QString &iid, const QString &token);

protected:
    void changeEvent(QEvent *event) override;
    void closeEvent(QCloseEvent *event) override;
    void dragEnterEvent(QDragEnterEvent *event) override;
    void dragMoveEvent(QDragMoveEvent *event) override;
    void dropEvent(QDropEvent *event) override;

private:
    QVariant stored(const QString &key, const QVariant &fallback = {}) const;
    void store(const QString &key, const QVariant &value);
    void connectPanel();
    void focusView();
    void onFitChanged(bool fit);
    void applyScaleMode();
    void fitRecoveryDesktop();
    void setKeyboardMode(vnc::KeyboardMode mode);
    void setLowColor(bool low);
    void setQuality(int quality);
    void setCodec(const QString &codec);
    void setFps(int fps);
    void setServerScale(int scale);
    void onServerScaling(int width, int height, bool supported);
    void showFixedResolution(int width, int height);
    void onClipboardToggled(bool enabled);
    void updateTitle();
    void startConnection();
    void loadParams();
    void connectWorker();
    void stopWorker();
    void setMessage(const QString &text);
    void onConnected(const QString &name, int width, int height);
    void onResized(int width, int height);
    void onFrame(const QRect &rect);
    void onFailed(const QString &message, bool needPassword);
    void reconnectTick();
    void askPassword(const QString &message);
    void onServerScreens(const QList<QRect> &screens);
    void onVeyonScreens(const QStringList &names, const QList<QRect> &geometries);
    void cycleScreen(bool forward);
    void detectScreens();
    void refreshScreens();
    void onScreenSelected(const QRect &rect);
    void onRemoteClipboard(const QString &text);
    void sendLocalClipboard(bool force);
    void onLocalClipboardChanged();
    void onFilesAvailable(bool available);
    void onFilesOffered(const vnc::FilesOffer &offer);
    void onTransferChanged(const vnc::TransferStatus &status);
    void startFetch(const vnc::FilesOffer &offer);
    void setClipboardFiles(const QStringList &paths);
    void abortTransfers(const QString &reason);
    TransferToast *toastFor(int id);
    void startPush(const QStringList &files);
    std::optional<bool> m_pasteAfterPush;  // вставить после передачи: Shift+Insert или Ctrl+V
    void placeToasts();
    void saveScreenshot();

    CoreConnection *m_connection;
    QString m_iid;
    // Ключ окна в реестре открытых окон (openVncViewer): хост и источник.
    QString m_registryKey;
    QString m_titleName;
    QString m_host;
    quint16 m_port = 0;
    QString m_password;
    bool m_paramsLoaded = false;
    // Хост ноды: поток идёт через туннель ядра (ответ GET /hosts/{iid}/vnc с tunnel).
    bool m_tunnel = false;
    // Veyon Server хоста: параметры и туннель с source=veyon, окно отдельное от окна VNC.
    bool m_veyon = false;
    // Экран установщика: параметры заданы окном, ядро их не знает.
    bool m_direct = false;
    // Пользователь сеанса от Veyon Server (полное имя, иначе логин) - в заголовке, как у Veyon.
    QString m_veyonUser;
    bool m_passwordEntered = false;
    ViewState m_viewState;
    QPointer<vnc::VncViewerWorker> m_worker;
    bool m_control = true;
    QTimer *m_recoveryResize = nullptr;
    bool m_connected = false;
    bool m_everConnected = false;
    QString m_desktopName;
    int m_reconnectAttempt = 0;
    QElapsedTimer m_reconnectClock;
    qint64 m_reconnectDeadline = 0;
    QString m_reconnectMessage;
    QList<QRect> m_serverScreens;
    QList<QRect> m_detectedScreens;
    QSize m_screenDetectSize;
    QRect m_currentScreen;
    std::optional<int> m_screenIndex;
    QString m_screenKey;
    QString m_lastRemoteClip;
    QString m_lastSentClip;
    // Файлы через буфер обмена: kmsvnc с сеансом пользователя, текущие передачи и плашки.
    bool m_filesAvailable = false;
    int m_nextTransfer = 1;
    int m_pushId = 0;
    int m_fetchId = 0;
    std::optional<vnc::FilesOffer> m_offer;
    // Файлы буфера этого компьютера, уже переданные на хост, и положенные окном с хоста:
    // повторно на хост они не уходят.
    QStringList m_pushedFiles;
    QStringList m_ownFiles;
    QHash<int, QPointer<TransferToast>> m_toasts;
    QPointer<TransferToast> m_offerToast;
    QList<QPointer<TransferToast>> m_toastOrder;
    bool m_clipboard = true;
    bool m_closing = false;
    bool m_lowColor = false;
    // Текущее подключение запрошено с 8 битами на пиксель.
    bool m_workerLowColor = false;
    int m_quality = vnc::DefaultQuality;
    QString m_codec;
    int m_fps = 0;
    QString m_scaleKey;
    int m_serverScale = 0;
    QSize m_serverFullSize;

    VncView *m_view = nullptr;
    QScrollArea *m_scroll = nullptr;
    VncControlPanel *m_panel = nullptr;
    QLabel *m_notice = nullptr;
    QTimer *m_noticeTimer = nullptr;
    QTimer *m_reconnectTimer = nullptr;
    QPointer<HostInfoStore> m_hostInfo;
    QTimer *m_userInfoTimer = nullptr;
    void requestUserInfo();
    void updateUserInfo();
    QTimer *m_screenTimer = nullptr;
};

// Пункты разрешения для экрана width x height: авто и целые делители.
QList<QPair<QString, int>> resolutionChoices(int width, int height);

// Открыть окно VNC хоста или поднять уже открытое (с новым режимом).
// hostInfo - сведения о хостах для строки «Пользователь» панели (может быть nullptr);
// veyon - экран через Veyon Server хоста (своё окно, не то же, что окно VNC).
VncViewerWindow *openVncViewer(CoreConnection *connection, const QString &iid, const QString &name,
                               const QString &host, bool control, HostInfoStore *hostInfo = nullptr,
                               bool veyon = false);
VncViewerWindow *findVncViewer(const QString &iid);
// Экран установщика системы на хосте iid (VNC установщика с адреса host:port и паролем): своё окно,
// не то же, что окно VNC хоста; повторный вызов поднимает его с новыми параметрами.
// Экран хоста из окон дисков: окно VNC хоста (туннель ядра), неподключённое переподключается.
VncViewerWindow *openHostScreen(CoreConnection *connection, const QString &iid, const QString &name,
                               const QString &host);
// Прямое подключение без ядра (проверки окна): своё окно, ключ «<iid>|direct».
VncViewerWindow *openVncViewerDirect(CoreConnection *connection, const QString &iid, const QString &name,
                                     const QString &host, quint16 port, const QString &password);
// Закрыть все окна VNC и дождаться потоков соединений (выход из программы).
void closeAllVncViewers();

} // namespace dno
