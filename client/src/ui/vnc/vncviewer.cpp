#include "ui/vnc/vncviewer.h"
#include "protocol/recovery.h"

#include "core/coreconnection.h"
#include "ui/main/hostinfo.h"
#include "ui/common/icons.h"
#include "ui/vnc/transfertoast.h"
#include "ui/vnc/vncviewerpanel.h"
#include "vnc/vncworker.h"

#include <QApplication>
#include <QClipboard>
#include <QCloseEvent>
#include <QCursor>
#include <QDateTime>
#include <QDir>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QFileDialog>
#include <QGuiApplication>
#include <QHash>
#include <QInputDialog>
#include <QJsonArray>
#include <QJsonObject>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMimeData>
#include <QMessageBox>
#include <QMouseEvent>
#include <QMutexLocker>
#include <QPainter>
#include <QPixmap>
#include <QScrollArea>
#include <QTimer>
#include <QUrl>
#include <QWheelEvent>

#include <cmath>
#include <functional>
#include <iterator>
#include <utility>

namespace dno {

namespace {

const QString kStateId = QStringLiteral("vnc_viewer");

// Файлы и папки в буфере обмена этого компьютера (пути), без чужих адресов.
QStringList localFiles(const QMimeData *mime)
{
    QStringList files;
    if (!mime || !mime->hasUrls())
        return files;
    for (const QUrl &url : mime->urls()) {
        if (url.isLocalFile() && !url.toLocalFile().isEmpty())
            files.append(url.toLocalFile());
    }
    return files;
}

QStringList localClipboardFiles()
{
    return localFiles(QGuiApplication::clipboard()->mimeData());
}
const int kReconnectDelaysSec[] = {2, 5, 10, 20, 30};

QHash<QString, QPointer<VncViewerWindow>> &windows()
{
    static QHash<QString, QPointer<VncViewerWindow>> registry;
    return registry;
}

// Окно одно на хост и источник: VNC и Veyon одного хоста - разные окна.
QString viewerKey(const QString &iid, const QString &host, bool veyon)
{
    return (iid.isEmpty() ? host : iid) + (veyon ? QStringLiteral("|veyon") : QString());
}

QString installerKey(const QString &iid, const QString &host)
{
    return (iid.isEmpty() ? host : iid) + QStringLiteral("|install");
}

// Область окна: изображение на всю площадь, панель поверх него.
class Stage : public QWidget
{
public:
    using QWidget::QWidget;
    QScrollArea *scroll = nullptr;
    VncControlPanel *panel = nullptr;
    QLabel *notice = nullptr;
    std::function<void()> placeToasts;

    // Плашка итога - у нижней кромки по центру, не шире окна.
    void placeNotice()
    {
        if (!notice)
            return;
        notice->setMaximumWidth(qMax(120, width() - 40));
        notice->adjustSize();
        notice->move((width() - notice->width()) / 2, height() - notice->height() - 24);
        notice->raise();
    }

protected:
    void resizeEvent(QResizeEvent *event) override
    {
        QWidget::resizeEvent(event);
        if (scroll)
            scroll->setGeometry(rect());
        if (panel)
            panel->relayout();
        placeNotice();
        if (placeToasts)
            placeToasts();
    }
};

} // namespace

// --- Изображение ---------------------------------------------------------------------------

VncView::VncView(QWidget *parent) : QWidget(parent), m_platform(QGuiApplication::platformName())
{
    setFocusPolicy(Qt::StrongFocus);
    setMouseTracking(true);
    setAttribute(Qt::WA_OpaquePaintEvent);
    setAttribute(Qt::WA_InputMethodEnabled, false);
    setMinimumSize(160, 120);
}

void VncView::setWorker(vnc::VncViewerWorker *worker)
{
    releaseInput();
    m_worker = worker;
    m_lastPoint.reset();
    m_cursorKnown = false;
    m_cursorImage = QImage();
    applyCursor();
    update();
}

QSize VncView::frameSize() const
{
    return m_worker ? m_worker->frameSize() : QSize();
}

void VncView::setScreen(const QRect &rect)
{
    m_screen = rect;
    m_cursorScale = 0;
    applyCursor();
    updateGeometry();
    update();
}

QRect VncView::sourceRect() const
{
    const QSize size = frameSize();
    const QRect full(0, 0, size.width(), size.height());
    if (!m_screen.isNull() && full.contains(m_screen))
        return m_screen;
    return full;
}

QSize VncView::sizeHint() const
{
    const QRect rect = sourceRect();
    return rect.isEmpty() ? QSize(800, 600) : rect.size();
}

VncView::Layout VncView::layout() const
{
    Layout result;
    result.source = sourceRect();
    if (result.source.isEmpty())
        return result;
    const double scale = fit ? qMin(double(width()) / result.source.width(), double(height()) / result.source.height())
                             : 1.0;
    const double w = result.source.width() * scale;
    const double h = result.source.height() * scale;
    result.target = QRectF(qMax(0.0, (width() - w) / 2), qMax(0.0, (height() - h) / 2), w, h);
    result.scale = scale;
    return result;
}

QRect VncView::mapFrameRect(const QRect &rect) const
{
    const Layout l = layout();
    if (l.scale <= 0)
        return {};
    const QRect part = rect.intersected(l.source);
    if (part.isEmpty())
        return {};
    const QRectF mapped(l.target.x() + (part.x() - l.source.x()) * l.scale,
                        l.target.y() + (part.y() - l.source.y()) * l.scale, part.width() * l.scale,
                        part.height() * l.scale);
    return mapped.toAlignedRect().adjusted(-1, -1, 1, 1);
}

std::optional<QPoint> VncView::toFrame(const QPointF &pos) const
{
    const Layout l = layout();
    if (l.scale <= 0)
        return std::nullopt;
    const double x = l.source.x() + (pos.x() - l.target.x()) / l.scale;
    const double y = l.source.y() + (pos.y() - l.target.y()) / l.scale;
    return QPoint(qBound(l.source.left(), int(x), l.source.right()), qBound(l.source.top(), int(y), l.source.bottom()));
}

void VncView::setRemoteCursor(const QImage &image, int hotX, int hotY)
{
    m_cursorKnown = true;
    m_cursorImage = image;
    m_cursorHotX = hotX;
    m_cursorHotY = hotY;
    m_cursorScale = 0;
    applyCursor();
}

void VncView::resetCursorScale()
{
    m_cursorScale = 0;
}

void VncView::applyCursor()
{
    if (viewOnly || !m_cursorKnown) {
        setCursor(Qt::ArrowCursor);
        return;
    }
    if (m_cursorImage.isNull()) {
        setCursor(Qt::BlankCursor);
        return;
    }
    double scale = layout().scale;
    if (scale <= 0)
        scale = 1.0;
    if (std::abs(scale - m_cursorScale) < 0.01)
        return;
    m_cursorScale = scale;
    QImage image = m_cursorImage;
    if (std::abs(scale - 1.0) >= 0.01) {
        const int w = qMax(1, int(std::lround(image.width() * scale)));
        const int h = qMax(1, int(std::lround(image.height() * scale)));
        image = image.scaled(w, h, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    }
    setCursor(QCursor(QPixmap::fromImage(image), int(std::lround(m_cursorHotX * scale)),
                      int(std::lround(m_cursorHotY * scale))));
}

void VncView::resizeEvent(QResizeEvent *event)
{
    QWidget::resizeEvent(event);
    applyCursor();
    emit viewResized();
}

void VncView::paintEvent(QPaintEvent *)
{
    QPainter painter(this);
    painter.fillRect(rect(), Qt::black);
    const Layout l = layout();
    if (m_worker && l.scale > 0) {
        if (l.scale < 0.99)  // при увеличении сглаживание только размывает текст
            painter.setRenderHint(QPainter::SmoothPixmapTransform);
        QMutexLocker locker(&m_worker->lock());
        const QImage &image = m_worker->image();
        if (!image.isNull())
            painter.drawImage(l.target, image, QRectF(l.source));
    }
    if (!message.isEmpty()) {
        QFont font = painter.font();
        font.setPointSizeF(qMax(font.pointSizeF(), 10.0) * 1.2);
        painter.setFont(font);
        const QRect box = rect().adjusted(40, 40, -40, -40);
        const QRect bounds =
            painter.boundingRect(box, Qt::AlignCenter | Qt::TextWordWrap, message).adjusted(-16, -10, 16, 10);
        painter.fillRect(bounds, QColor(0, 0, 0, 190));
        painter.setPen(QColor(235, 235, 235));
        painter.drawText(box, Qt::AlignCenter | Qt::TextWordWrap, message);
    }
}

bool VncView::inputEnabled() const
{
    return !viewOnly && m_worker && message.isEmpty();
}

void VncView::releaseInput()
{
    if (m_worker) {
        for (auto it = m_pressed.crbegin(); it != m_pressed.crend(); ++it)
            m_worker->sendKey(it->second, false);
        if (m_buttons && m_lastPoint)
            m_worker->sendPointer(0, m_lastPoint->x(), m_lastPoint->y());
    }
    m_pressed.clear();
    m_swallowed.clear();
    m_buttons = 0;
    m_wheel[0] = m_wheel[1] = 0;
}

void VncView::sendPaste(bool shiftInsert)
{
    if (!m_worker || viewOnly)
        return;
    // X11: Shift_L/Shift_R, Control_L/Control_R, Insert, v.
    const quint32 left = shiftInsert ? 0xffe1 : 0xffe3;
    const quint32 key = shiftInsert ? 0xff63 : 0x76;
    const bool held = std::any_of(m_pressed.cbegin(), m_pressed.cend(), [left](const QPair<quint32, quint32> &item) {
        return item.second == left || item.second == left + 1;
    });
    if (held) {
        m_worker->sendKey(key, true);
        m_worker->sendKey(key, false);
    } else {
        sendCombo({left, key});
    }
}

void VncView::sendCombo(const QList<quint32> &keysyms)
{
    if (!m_worker || viewOnly)
        return;
    for (const quint32 keysym : keysyms)
        m_worker->sendKey(keysym, true);
    for (auto it = keysyms.crbegin(); it != keysyms.crend(); ++it)
        m_worker->sendKey(*it, false);
}

bool VncView::event(QEvent *event)
{
    if (viewOnly && cycleScreensWithTab && event->type() == QEvent::KeyPress) {
        const int key = static_cast<QKeyEvent *>(event)->key();
        if (key == Qt::Key_Tab || key == Qt::Key_Backtab) {
            emit screenCycleRequested(key == Qt::Key_Tab);
            return true;
        }
    }
    if (inputEnabled()) {
        switch (event->type()) {
        case QEvent::ShortcutOverride:
            // Сочетания программы не перехватывают клавиши удалённого экрана.
            event->accept();
            return true;
        case QEvent::KeyPress:
            key(static_cast<QKeyEvent *>(event), true);
            return true;
        case QEvent::KeyRelease:
            key(static_cast<QKeyEvent *>(event), false);
            return true;
        default:
            break;
        }
    }
    return QWidget::event(event);
}

void VncView::key(QKeyEvent *event, bool down)
{
    if (!m_worker)
        return;
    const quint32 ident = event->nativeScanCode() ? event->nativeScanCode() : quint32(event->key());
    if (m_swallowed.contains(ident)) {
        // Забранное нажатие вставки: ни повтор, ни отпускание хосту не уходят.
        if (!down && !event->isAutoRepeat())
            m_swallowed.removeOne(ident);
        return;
    }
    if (down && !event->isAutoRepeat() && pasteInterceptor) {
        const Qt::KeyboardModifiers mods =
            event->modifiers() & (Qt::ControlModifier | Qt::ShiftModifier | Qt::AltModifier | Qt::MetaModifier);
        // Клавиша V по виртуальному коду: в русской раскладке key() другой.
        const quint32 virtualKey = event->nativeVirtualKey();
        const bool ctrlV = mods == Qt::ControlModifier &&
                           (event->key() == Qt::Key_V || virtualKey == 0x56 || virtualKey == 0x76);
        const bool shiftInsert = mods == Qt::ShiftModifier && event->key() == Qt::Key_Insert;
        if ((ctrlV || shiftInsert) && pasteInterceptor(shiftInsert)) {
            m_swallowed.append(ident);
            return;
        }
    }
    std::optional<quint32> keysym;
    const auto found = std::find_if(m_pressed.begin(), m_pressed.end(),
                                    [ident](const QPair<quint32, quint32> &item) { return item.first == ident; });
    if (!down) {
        if (event->isAutoRepeat())
            return;
        if (found != m_pressed.end()) {
            keysym = found->second;
            m_pressed.erase(found);
        }
    } else if (event->isAutoRepeat() && found != m_pressed.end()) {
        keysym = found->second;
    }
    if (!keysym) {
        keysym = vnc::keyToKeysym(event->key(), event->text(), event->modifiers(), event->nativeScanCode(), m_platform,
                                  keyboardMode);
    }
    if (!keysym)
        return;
    if (down) {
        if (found != m_pressed.end())
            found->second = *keysym;
        else
            m_pressed.append({ident, *keysym});
    }
    m_worker->sendKey(*keysym, down);
}

void VncView::focusOutEvent(QFocusEvent *event)
{
    releaseInput();
    QWidget::focusOutEvent(event);
}

void VncView::sendMouse(QMouseEvent *event)
{
    if (!inputEnabled())
        return;
    const std::optional<QPoint> point = toFrame(event->position());
    if (!point)
        return;
    int mask = 0;
    const Qt::MouseButtons buttons = event->buttons();
    if (buttons & Qt::LeftButton)
        mask |= 1;
    if (buttons & Qt::MiddleButton)
        mask |= 2;
    if (buttons & Qt::RightButton)
        mask |= 4;
    m_buttons = mask;
    m_lastPoint = point;
    m_worker->sendPointer(m_buttons, point->x(), point->y());
}

void VncView::mousePressEvent(QMouseEvent *event)
{
    setFocus(Qt::MouseFocusReason);
    sendMouse(event);
}

void VncView::mouseReleaseEvent(QMouseEvent *event)
{
    sendMouse(event);
}

void VncView::mouseMoveEvent(QMouseEvent *event)
{
    sendMouse(event);
}

void VncView::mouseDoubleClickEvent(QMouseEvent *event)
{
    sendMouse(event);
}

void VncView::wheelEvent(QWheelEvent *event)
{
    if (!inputEnabled()) {
        QWidget::wheelEvent(event);
        return;
    }
    const std::optional<QPoint> point = toFrame(event->position());
    if (!point)
        return;
    const QPoint delta = event->angleDelta();
    m_wheel[0] += delta.x();
    m_wheel[1] += delta.y();
    // Кнопки RFB: 4/5 - вертикальная прокрутка, 6/7 - горизонтальная.
    const struct {
        int axis;
        int positive;
        int negative;
    } axes[] = {{1, 8, 16}, {0, 32, 64}};
    for (const auto &axis : axes) {
        while (std::abs(m_wheel[axis.axis]) >= 120) {
            const int bit = m_wheel[axis.axis] > 0 ? axis.positive : axis.negative;
            m_wheel[axis.axis] -= m_wheel[axis.axis] > 0 ? 120 : -120;
            m_worker->sendPointer(m_buttons | bit, point->x(), point->y());
            m_worker->sendPointer(m_buttons, point->x(), point->y());
        }
    }
    event->accept();
}

// --- Окно ----------------------------------------------------------------------------------

VncViewerWindow::VncViewerWindow(CoreConnection *connection, const QString &iid, const QString &name,
                                 const QString &host, bool control, bool veyon, const std::optional<Direct> &direct)
    : QMainWindow(nullptr), m_connection(connection), m_iid(iid), m_host(host), m_veyon(veyon), m_control(control)
{
    setAttribute(Qt::WA_DeleteOnClose);
    setWindowIcon(icons::icon(QStringLiteral("menu_vnc")));
    setAcceptDrops(true);
    m_titleName = name.trimmed().isEmpty() ? host : name.trimmed();
    m_registryKey = viewerKey(iid, host, veyon);
    if (direct) {
        m_direct = true;
        m_tunnel = direct->recovery || direct->console;
        m_console = direct->console;
        m_port = direct->port;
        m_password = direct->password;
        m_paramsLoaded = true;
        m_registryKey = installerKey(iid, host);
    }
    // Выбранный монитор - номер в раскладке, а не прямоугольник: после смены разрешения
    // или переподключения координаты другие, выбор остаётся. Запоминается для хоста.
    m_screenKey = QStringLiteral("screen:") + (iid.isEmpty() ? host : iid);
    bool ok = false;
    const int screenIndex = stored(m_screenKey, -1).toInt(&ok);
    if (ok && screenIndex >= 0)
        m_screenIndex = screenIndex;
    m_clipboard = stored(QStringLiteral("clipboard"), true).toBool();

    m_view = new VncView;
    m_view->pasteInterceptor = [this](bool shiftInsert) { return pasteLocalFiles(shiftInsert); };
    m_view->cycleScreensWithTab = veyon;
    connect(m_view, &VncView::screenCycleRequested, this, &VncViewerWindow::cycleScreen);
    m_view->fit = stored(QStringLiteral("fit"), true).toBool();
    if (isRecoveryScreen()) {
        m_recoveryResize = new QTimer(this);
        m_recoveryResize->setSingleShot(true);
        m_recoveryResize->setInterval(250);
        connect(m_view, &VncView::viewResized, this, [this] { m_recoveryResize->start(); });
        connect(m_recoveryResize, &QTimer::timeout, this, &VncViewerWindow::fitRecoveryDesktop);
    }
    m_view->keyboardMode = vnc::keyboardModeFromKey(stored(QStringLiteral("keyboard"), QStringLiteral("physical")).toString());
    m_lowColor = stored(QStringLiteral("low_color"), false).toBool();
    // Качество JPEG: целое 0-9, -1 в настройках - без потерь.
    const QVariant quality = stored(QStringLiteral("quality"), vnc::DefaultQuality);
    const int qualityValue = quality.toInt(&ok);
    m_quality = ok && qualityValue >= -1 && qualityValue <= 9 ? qualityValue : vnc::DefaultQuality;
    const QString codec = stored(QStringLiteral("codec"), QStringLiteral("tight")).toString();
    m_codec = vnc::codecFromKey(codec) ? codec : QStringLiteral("tight");
    const int fps = stored(QStringLiteral("fps"), 0).toInt(&ok);
    m_fps = ok && vnc::fpsLimits().contains(fps) ? fps : 0;
    // Разрешение - для каждого хоста своё (экраны разные), как в RustDesk.
    m_scaleKey = QStringLiteral("resolution:") + (iid.isEmpty() ? host : iid);
    const QVariant scale = stored(m_scaleKey, QStringLiteral("auto"));
    const int divisor = scale.toString() == QLatin1String("auto") ? vnc::ScaleAuto : scale.toInt(&ok);
    m_serverScale = vnc::validScale(divisor) ? divisor : vnc::ScaleAuto;

    auto *stage = new Stage;
    m_scroll = new QScrollArea(stage);
    m_scroll->setAlignment(Qt::AlignCenter);
    m_scroll->setFrameShape(QFrame::NoFrame);
    m_scroll->setStyleSheet(QStringLiteral("QScrollArea { background: black; }"));
    m_scroll->setWidget(m_view);
    stage->scroll = m_scroll;
    m_panel = new VncControlPanel(stage);
    stage->panel = m_panel;
    m_notice = new QLabel(stage);
    m_notice->setObjectName(QStringLiteral("vncNotice"));
    m_notice->setTextFormat(Qt::PlainText);
    m_notice->setWordWrap(true);
    m_notice->setAttribute(Qt::WA_TransparentForMouseEvents);
    m_notice->hide();
    stage->notice = m_notice;
    m_noticeTimer = new QTimer(this);
    m_noticeTimer->setSingleShot(true);
    connect(m_noticeTimer, &QTimer::timeout, m_notice, &QWidget::hide);
    setCentralWidget(stage);
    connectPanel();
    if (m_veyon) {
        // Источник Veyon Server: те же настройки изображения и ввода, что у VNC (общие для окна);
        // буфер обмена от клиента прокси Veyon не пропускает.
        m_panel->setVeyonMode(true);
        m_clipboard = false;
    }

    m_reconnectTimer = new QTimer(this);
    m_reconnectTimer->setInterval(1000);
    connect(m_reconnectTimer, &QTimer::timeout, this, &VncViewerWindow::reconnectTick);
    m_screenTimer = new QTimer(this);
    m_screenTimer->setSingleShot(true);
    connect(m_screenTimer, &QTimer::timeout, this, &VncViewerWindow::detectScreens);
    m_reconnectClock.start();

    stage->placeToasts = [this] { placeToasts(); };
    connect(QGuiApplication::clipboard(), &QClipboard::dataChanged, this, &VncViewerWindow::onLocalClipboardChanged);

    applyScaleMode();
    setControl(control);
    const QByteArray geometry = stored(QStringLiteral("geometry")).toByteArray();
    if (!geometry.isEmpty())
        restoreGeometry(geometry);
    else
        resize(1280, 820);
    startConnection();
}

VncViewerWindow::~VncViewerWindow()
{
    stopWorker();
    // Плашки - дочерние виджеты окна и удаляются после его полей: их сигналы окну больше не нужны.
    for (const QPointer<TransferToast> &toast : std::as_const(m_toastOrder)) {
        if (toast)
            toast->disconnect(this);
    }
    if (auto *stage = static_cast<Stage *>(centralWidget()))
        stage->placeToasts = nullptr;
}

QVariant VncViewerWindow::stored(const QString &key, const QVariant &fallback) const
{
    const QVariant value = m_viewState.get(kStateId, key, fallback);
    return value.isValid() ? value : fallback;
}

void VncViewerWindow::store(const QString &key, const QVariant &value)
{
    m_viewState.set(kStateId, key, value);
}

// --- Панель --------------------------------------------------------------------------------

void VncViewerWindow::connectPanel()
{
    m_panel->setTitle(m_titleName);
    m_panel->setFit(m_view->fit);
    m_panel->setKeyboardMode(m_view->keyboardMode);
    m_panel->setLowColor(m_lowColor);
    m_panel->setQuality(m_quality);
    m_panel->setCodec(m_codec);
    m_panel->setFps(m_fps);
    m_panel->setClipboard(m_clipboard);
    m_panel->setScreens({}, QRect());
    connect(m_panel, &VncControlPanel::modeChanged, this, [this](bool control) {
        setControl(control);
        focusView();
    });
    connect(m_panel, &VncControlPanel::screenSelected, this, &VncViewerWindow::onScreenSelected);
    connect(m_panel, &VncControlPanel::fitChanged, this, &VncViewerWindow::onFitChanged);
    connect(m_panel, &VncControlPanel::comboRequested, this, [this](const QList<quint32> &keysyms) {
        m_view->sendCombo(keysyms);
        focusView();
    });
    connect(m_panel, &VncControlPanel::clipboardToggled, this, &VncViewerWindow::onClipboardToggled);
    connect(m_panel, &VncControlPanel::screenshotRequested, this, &VncViewerWindow::saveScreenshot);
    connect(m_panel, &VncControlPanel::fullscreenToggled, this, [this](bool checked) {
        if (checked)
            showFullScreen();
        else
            showNormal();
        focusView();
    });
    connect(m_panel, &VncControlPanel::keyboardModeChanged, this, &VncViewerWindow::setKeyboardMode);
    connect(m_panel, &VncControlPanel::lowColorChanged, this, &VncViewerWindow::setLowColor);
    connect(m_panel, &VncControlPanel::qualityChanged, this, &VncViewerWindow::setQuality);
    connect(m_panel, &VncControlPanel::codecChanged, this, &VncViewerWindow::setCodec);
    connect(m_panel, &VncControlPanel::resolutionChanged, this, &VncViewerWindow::setServerScale);
    connect(m_panel, &VncControlPanel::fpsChanged, this, &VncViewerWindow::setFps);
    connect(m_panel, &VncControlPanel::reconnectRequested, this, &VncViewerWindow::manualReconnect);
    connect(m_panel, &VncControlPanel::closeRequested, this, &QWidget::close);
    connect(m_panel, &VncControlPanel::featureRequested, this, [this](const QString &token) {
        emit featureRequested(m_iid, token);
    });
}

void VncViewerWindow::showNotice(const QString &text, const QString &state)
{
    // Рамка по состоянию, фон тёмный полупрозрачный: изображение под плашкой любое.
    const QString border = state == QLatin1String("ok")      ? QStringLiteral("#3fb950")
                           : state == QLatin1String("error") ? QStringLiteral("#f85149")
                                                             : QStringLiteral("#8b949e");
    m_notice->setStyleSheet(QStringLiteral("#vncNotice { background: rgba(20, 20, 20, 210); color: white;"
                                           " border: 1px solid %1; border-radius: 8px; padding: 8px 14px; }")
                                .arg(border));
    m_notice->setText(text);
    m_notice->show();
    static_cast<Stage *>(centralWidget())->placeNotice();
    m_noticeTimer->start(state == QLatin1String("busy") ? NoticeBusyMs : NoticeMs);
}

void VncViewerWindow::focusView()
{
    m_view->setFocus(Qt::OtherFocusReason);
}

// --- Режимы --------------------------------------------------------------------------------

void VncViewerWindow::setControl(bool control)
{
    m_control = control;
    m_panel->setMode(control);
    m_view->releaseInput();
    m_view->viewOnly = !control;
    m_view->resetCursorScale();
    m_view->applyCursor();
    if (m_worker && m_connected) {
        m_worker->setCursorShape(control);
        if (control) {
            sendLocalClipboard(true);
            if (m_offer && !m_fetchId && m_offer->bytes <= AutoFetchBytes)
                startFetch(*m_offer);
        }
    }
    updateTitle();
}

void VncViewerWindow::onFitChanged(bool fit)
{
    m_view->fit = fit;
    store(QStringLiteral("fit"), fit);
    m_panel->setFit(fit);
    applyScaleMode();
    fitRecoveryDesktop();
    focusView();
}

QSize VncViewerWindow::recoveryDesktopSize(QSize viewport)
{
    // Размер Qt уже учитывает масштаб монитора оператора. В маленьком окне
    // сохраняем место для кнопок Anaconda, вписывая весь кадр с теми же пропорциями.
    const QSize minimum(1024, 768);
    const QSize maximum(3840, 2160);
    if (viewport.isEmpty())
        return {};
    if (viewport.width() < minimum.width() || viewport.height() < minimum.height())
        viewport.scale(minimum, Qt::KeepAspectRatioByExpanding);
    if (viewport.width() > maximum.width() || viewport.height() > maximum.height())
        viewport.scale(maximum, Qt::KeepAspectRatio);
    return viewport.expandedTo(minimum);
}

void VncViewerWindow::fitRecoveryDesktop()
{
    if (isRecoveryScreen() && m_connected && m_worker && m_view->fit && !isMinimized())
        m_worker->setRecoverySize(recoveryDesktopSize(m_scroll->viewport()->size()));
}

void VncViewerWindow::applyScaleMode()
{
    if (m_view->fit) {
        m_scroll->setWidgetResizable(true);
    } else {
        m_scroll->setWidgetResizable(false);
        m_view->resize(m_view->sizeHint());
    }
    m_view->resetCursorScale();
    m_view->applyCursor();
    m_view->update();
}

void VncViewerWindow::setKeyboardMode(vnc::KeyboardMode mode)
{
    m_view->releaseInput();
    m_view->keyboardMode = mode;
    store(QStringLiteral("keyboard"), vnc::keyboardModeKey(mode));
    m_panel->setKeyboardMode(mode);
    focusView();
}

void VncViewerWindow::setLowColor(bool low)
{
    m_panel->setLowColor(low);
    if (low == m_lowColor)
        return;
    m_lowColor = low;
    store(QStringLiteral("low_color"), low);
    connectWorker();
}

void VncViewerWindow::setQuality(int quality)
{
    m_panel->setQuality(quality);
    if (quality == m_quality)
        return;
    m_quality = quality;
    store(QStringLiteral("quality"), quality);
    if (m_worker)
        m_worker->setQuality(quality);
    focusView();
}

void VncViewerWindow::setCodec(const QString &codec)
{
    m_panel->setCodec(codec);
    if (codec == m_codec)
        return;
    m_codec = codec;
    store(QStringLiteral("codec"), codec);
    if (m_worker)
        m_worker->setCodec(vnc::codecFromKey(codec).value_or(vnc::Codec::Tight));
    focusView();
}

void VncViewerWindow::setFps(int fps)
{
    m_panel->setFps(fps);
    if (fps == m_fps)
        return;
    m_fps = fps;
    store(QStringLiteral("fps"), fps);
    if (m_worker)
        m_worker->setMaxFps(fps);
    focusView();
}

void VncViewerWindow::setServerScale(int scale)
{
    m_panel->setResolution(scale);
    if (scale == m_serverScale)
        return;
    m_serverScale = scale;
    store(m_scaleKey, scale == vnc::ScaleAuto ? QVariant(QStringLiteral("auto")) : QVariant(scale));
    if (m_worker)
        m_worker->setScale(scale);
    focusView();
}

void VncViewerWindow::onServerScaling(int width, int height, bool supported)
{
    m_serverFullSize = supported ? QSize(width, height) : QSize();
    if (supported)
        m_panel->setResolutionChoices(resolutionChoices(width, height), m_serverScale);
}

void VncViewerWindow::showFixedResolution(int width, int height)
{
    // Сервер без уменьшения кадра: в меню только его размер, недоступный для выбора.
    if (!m_serverFullSize.isValid())
        m_panel->setResolutionChoices({}, std::nullopt,
                                      QStringLiteral("%1×%2 - сервер не уменьшает кадр").arg(width).arg(height));
}

void VncViewerWindow::onClipboardToggled(bool enabled)
{
    m_clipboard = enabled;
    store(QStringLiteral("clipboard"), enabled);
    if (enabled)
        sendLocalClipboard(true);
    focusView();
}

void VncViewerWindow::updateTitle()
{
    const QString mode = m_control ? QString() : QStringLiteral(" - просмотр");
    if (m_veyon) {
        // Как окно удалённого доступа Veyon: пользователь сеанса, компьютер.
        const QString prefix = m_veyonUser.isEmpty() ? QString() : m_veyonUser + QStringLiteral(" - ");
        setWindowTitle(QStringLiteral("%1%2 - Veyon%3").arg(prefix, m_titleName, mode));
        return;
    }
    if (m_console && (m_desktopName.isEmpty() || m_desktopName == recovery::consoleDesktop)) {
        setWindowTitle(QStringLiteral("DNO Recovery - %1%2").arg(m_titleName, mode));
        return;
    }
    if (m_direct) {
        setWindowTitle(QStringLiteral("Установка - %1%2").arg(m_titleName, mode));
        return;
    }
    setWindowTitle(QStringLiteral("VNC - %1%2").arg(m_titleName, mode));
}

// --- Соединение ------------------------------------------------------------------------

void VncViewerWindow::startConnection()
{
    if (m_paramsLoaded)
        connectWorker();
    else
        loadParams();
}

void VncViewerWindow::loadParams()
{
    stopWorker();
    m_reconnectTimer->stop();
    const QString text = QStringLiteral("Подключение к %1…").arg(m_host);
    setMessage(text);
    m_panel->setStatus(text, VncControlPanel::State::Connecting);
    if (!m_connection) {
        setMessage(QStringLiteral("Нет связи с ядром программы"));
        return;
    }
    CoreConnection::Query query;
    if (m_veyon)
        query.append({QStringLiteral("source"), QStringLiteral("veyon")});
    m_connection->request(QByteArrayLiteral("GET"), QStringLiteral("/hosts/%1/vnc").arg(m_iid), {}, query, this,
                          [this](const ApiResult &result) {
        if (m_closing)
            return;
        if (!result.ok) {
            const QString message = QStringLiteral("Не удалось получить настройки VNC: %1").arg(result.message);
            m_panel->setStatus(message, VncControlPanel::State::Error);
            setMessage(message + QStringLiteral("\n\nНажмите «Переподключить» на панели вверху."));
            return;
        }
        const QJsonObject data = result.object();
        const QString host = data.value(QStringLiteral("host")).toString();
        if (!host.isEmpty())
            m_host = host;
        m_port = quint16(data.value(QStringLiteral("port")).toInt(5900));
        m_tunnel = data.value(QStringLiteral("tunnel")).toBool();
        if (!m_passwordEntered)
            m_password = data.value(QStringLiteral("password")).toString();
        m_paramsLoaded = true;
        connectWorker();
    });
}

void VncViewerWindow::connectWorker()
{
    if (!m_paramsLoaded) {
        loadParams();
        return;
    }
    stopWorker();
    m_reconnectTimer->stop();
    vnc::VncViewerWorker::Options options;
    options.host = m_host;
    options.port = m_port;
    options.password = m_password;
    // Экран консоли отдаёт только 32 бита на пиксель.
    options.lowColor = m_lowColor && !m_console;
    options.cursorShape = m_control;
    options.quality = m_quality;
    options.codec = vnc::codecFromKey(m_codec).value_or(vnc::Codec::Tight);
    options.scale = m_serverScale;
    options.maxFps = m_fps;
    if (m_tunnel) {
        // Адрес и токен берутся при каждом подключении: ядро могло перезапуститься.
        if (m_connection)
            options.tunnel = m_connection->webSocketRequest(QStringLiteral("/hosts/%1/vnc/tunnel").arg(m_iid));
        if ((m_veyon || m_direct) && !options.tunnel.url().isEmpty()) {
            QUrl url = options.tunnel.url();
            url.setQuery(m_console ? recovery::consoleQuery
                                   : m_direct ? recovery::screenQuery : QStringLiteral("source=veyon"));
            options.tunnel.setUrl(url);
        }
        if (options.tunnel.url().isEmpty()) {
            onFailed(QStringLiteral("Нет связи с ядром программы"), false);
            return;
        }
    }
    auto *worker = new vnc::VncViewerWorker(options);
    connect(worker, &vnc::VncViewerWorker::connected, this, [this, worker](const QString &name, int w, int h) {
        if (worker == m_worker)
            onConnected(name, w, h);
    });
    connect(worker, &vnc::VncViewerWorker::resized, this, [this, worker](int w, int h) {
        if (worker == m_worker)
            onResized(w, h);
    });
    connect(worker, &vnc::VncViewerWorker::frameUpdated, this, [this, worker](const QRect &rect) {
        if (worker == m_worker)
            onFrame(rect);
    });
    connect(worker, &vnc::VncViewerWorker::screensChanged, this, [this, worker](const QList<QRect> &screens) {
        if (worker == m_worker)
            onServerScreens(screens);
    });
    connect(worker, &vnc::VncViewerWorker::cursorChanged, this, [this, worker](const QImage &image, int x, int y) {
        if (worker == m_worker)
            m_view->setRemoteCursor(image, x, y);
    });
    connect(worker, &vnc::VncViewerWorker::clipboardReceived, this, [this, worker](const QString &text) {
        if (worker == m_worker)
            onRemoteClipboard(text);
    });
    connect(worker, &vnc::VncViewerWorker::filesAvailable, this, [this, worker](bool available, const QString &) {
        if (worker == m_worker)
            onFilesAvailable(available);
    });
    connect(worker, &vnc::VncViewerWorker::filesOffered, this, [this, worker](const vnc::FilesOffer &offer) {
        if (worker == m_worker)
            onFilesOffered(offer);
    });
    connect(worker, &vnc::VncViewerWorker::transferChanged, this, [this, worker](const vnc::TransferStatus &status) {
        if (worker == m_worker)
            onTransferChanged(status);
    });
    connect(worker, &vnc::VncViewerWorker::bell, this, [] { QApplication::beep(); });
    connect(worker, &vnc::VncViewerWorker::failed, this, [this, worker](const QString &message, bool needPassword) {
        if (worker == m_worker)
            onFailed(message, needPassword);
    });
    connect(worker, &vnc::VncViewerWorker::serverScaling, this, [this, worker](int w, int h, bool supported) {
        if (worker == m_worker)
            onServerScaling(w, h, supported);
    });
    connect(worker, &vnc::VncViewerWorker::veyonUser, this,
            [this, worker](const QString &login, const QString &fullName) {
                if (worker != m_worker)
                    return;
                m_veyonUser = fullName.isEmpty() ? login.section(QLatin1Char('\\'), -1) : fullName;
                updateTitle();
            });
    connect(worker, &vnc::VncViewerWorker::veyonScreens, this,
            [this, worker](const QStringList &names, const QList<QRect> &geometries) {
                if (worker == m_worker)
                    onVeyonScreens(names, geometries);
            });
    m_serverFullSize = QSize();
    m_panel->setResolutionChoices({}, std::nullopt);
    m_worker = worker;
    m_connected = false;
    m_serverScreens.clear();
    m_view->setWorker(worker);
    const QString text = QStringLiteral("Подключение к %1:%2…").arg(m_host).arg(m_port);
    setMessage(text);
    m_panel->setStatus(text, VncControlPanel::State::Connecting);
    worker->start();
}

void VncViewerWindow::stopWorker()
{
    vnc::VncViewerWorker *worker = m_worker.data();
    m_worker = nullptr;
    m_connected = false;
    abortTransfers(QStringLiteral("Соединение с хостом прервано"));
    // Виджет отвязывается всегда: поток мог завершиться сам (обрыв, отказ сервера).
    if (m_view)
        m_view->setWorker(nullptr);
    if (worker) {
        worker->disconnect(this);
        worker->stop();
    }
}

void VncViewerWindow::manualReconnect()
{
    m_reconnectAttempt = 0;
    if (m_paramsLoaded)
        connectWorker();
    else
        loadParams();
}

void VncViewerWindow::setMessage(const QString &text)
{
    m_view->message = text;
    m_view->update();
}

void VncViewerWindow::onConnected(const QString &name, int width, int height)
{
    m_connected = true;
    m_everConnected = true;
    m_reconnectAttempt = 0;
    m_desktopName = name;
    setMessage(QString());
    // Окно консоли Recovery: после запуска установки ISO с консоли тот же туннель ведёт к экрану установщика.
    const quint16 port = m_console && name != recovery::consoleDesktop ? recovery::screenPort : m_port;
    m_panel->setStatus(QStringLiteral("Подключено, %1:%2").arg(m_host).arg(port), VncControlPanel::State::Connected);
    updateTitle();
    requestUserInfo();
    // Подтверждение kmsvnc приходит сразу после SetEncodings; без него через секунду
    // меню показывает размер экрана как единственный.
    if (isRecoveryScreen()) {
        fitRecoveryDesktop();
    } else {
        QPointer<vnc::VncViewerWorker> current = m_worker;
        QTimer::singleShot(1000, this, [this, current, width, height] {
            if (current && current == m_worker)
                showFixedResolution(width, height);
        });
    }
    m_worker->setCursorShape(m_control);
    sendLocalClipboard(true);
    focusView();
    if (m_serverScreens.isEmpty())
        m_screenTimer->start(ScreenDetectDelayMs);
}

void VncViewerWindow::onResized(int width, int height)
{
    if (isRecoveryScreen())
        m_panel->setResolutionChoices({}, std::nullopt, QStringLiteral("%1×%2").arg(width).arg(height));
    if (m_screenDetectSize.isValid() && m_screenDetectSize != QSize(width, height)) {
        m_detectedScreens.clear();
        m_screenDetectSize = QSize();
        if (m_serverScreens.isEmpty())
            m_screenTimer->start(ScreenDetectDelayMs);
    }
    refreshScreens();
    applyScaleMode();
}

void VncViewerWindow::onFrame(const QRect &rect)
{
    const QRect mapped = m_view->mapFrameRect(rect);
    if (!mapped.isEmpty())
        m_view->update(mapped);
}

void VncViewerWindow::onFailed(const QString &message, bool needPassword)
{
    const bool wasConnected = m_connected;
    stopWorker();
    m_panel->setStatus(message, VncControlPanel::State::Error);
    if (needPassword && !isRecoveryScreen()) {
        setMessage(message);
        QTimer::singleShot(0, this, [this, message] { askPassword(message); });
        return;
    }
    if (wasConnected || m_everConnected) {
        const int count = int(std::size(kReconnectDelaysSec));
        const int delay = kReconnectDelaysSec[qMin(m_reconnectAttempt, count - 1)];
        ++m_reconnectAttempt;
        m_reconnectDeadline = m_reconnectClock.elapsed() + delay * 1000;
        m_reconnectMessage = message;
        reconnectTick();
        m_reconnectTimer->start();
    } else {
        setMessage(message + QStringLiteral("\n\nНажмите «Переподключить» на панели вверху."));
    }
}

void VncViewerWindow::reconnectTick()
{
    const qint64 remaining = m_reconnectDeadline - m_reconnectClock.elapsed();
    if (remaining <= 0) {
        m_reconnectTimer->stop();
        connectWorker();
        return;
    }
    setMessage(QStringLiteral("%1\n\nПереподключение через %2 с…")
                   .arg(m_reconnectMessage)
                   .arg(int((remaining + 999) / 1000)));
}

void VncViewerWindow::askPassword(const QString &message)
{
    if (m_closing)
        return;
    bool ok = false;
    const QString password =
        QInputDialog::getText(this, QStringLiteral("Пароль VNC"),
                              QStringLiteral("%1.\nПароль VNC для %2:").arg(message, m_host), QLineEdit::Password,
                              QString(), &ok);
    if (m_closing)
        return;
    if (ok && !password.isEmpty()) {
        m_password = password;
        m_passwordEntered = true;
        connectWorker();
    } else {
        setMessage(message + QStringLiteral("\n\nНажмите «Переподключить», чтобы ввести пароль."));
    }
}

// --- Экраны --------------------------------------------------------------------------------

void VncViewerWindow::onServerScreens(const QList<QRect> &screens)
{
    m_serverScreens = screens;
    if (m_serverScreens.size() > 1)
        m_screenTimer->stop();
    refreshScreens();
}

void VncViewerWindow::onVeyonScreens(const QStringList &names, const QList<QRect> &geometries)
{
    Q_UNUSED(names)
    // Геометрия мониторов - в координатах рабочего стола, кадр начинается с его левого верхнего угла.
    QPoint origin;
    for (const QRect &rect : geometries) {
        origin.setX(qMin(origin.x(), rect.x()));
        origin.setY(qMin(origin.y(), rect.y()));
    }
    QList<QRect> screens;
    for (const QRect &rect : geometries)
        screens << rect.translated(-origin);
    onServerScreens(screens);
}

void VncViewerWindow::cycleScreen(bool forward)
{
    // Порядок как у окна Veyon: все экраны, затем мониторы по порядку и снова все.
    const QList<QRect> screens = availableScreens();
    if (screens.size() < 2)
        return;
    const int count = int(screens.size());
    int index = m_screenIndex ? *m_screenIndex : -1;
    if (forward)
        index = index < count - 1 ? index + 1 : -1;
    else
        index = index == -1 ? count - 1 : index - 1;
    const QRect rect = index >= 0 ? screens.at(index) : QRect();
    m_panel->setScreens(screens, rect);
    onScreenSelected(rect);
}

void VncViewerWindow::detectScreens()
{
    // Раскладка по SSH, если сервер не сообщил несколько мониторов.
    if (!m_connected || m_serverScreens.size() > 1 || !m_connection)
        return;
    const QSize size = m_view->frameSize();
    if (size.isEmpty() || size == m_screenDetectSize)
        return;
    m_screenDetectSize = size;
    const int width = size.width();
    const int height = size.height();
    m_connection->request(
        QByteArrayLiteral("POST"), QStringLiteral("/hosts/%1/vnc/screens").arg(m_iid),
        QJsonObject{{QStringLiteral("width"), width}, {QStringLiteral("height"), height}}, {}, this,
        [this, width, height](const ApiResult &result) {
            if (!result.ok || m_closing || m_view->frameSize() != QSize(width, height))
                return;
            m_detectedScreens.clear();
            for (const QJsonValue &value : result.object().value(QStringLiteral("screens")).toArray()) {
                const QJsonArray rect = value.toArray();
                if (rect.size() == 4)
                    m_detectedScreens.append(QRect(rect.at(0).toInt(), rect.at(1).toInt(), rect.at(2).toInt(),
                                                   rect.at(3).toInt()));
            }
            refreshScreens();
        },
        60000);
}

QList<QRect> VncViewerWindow::availableScreens() const
{
    const QList<QRect> &source = m_serverScreens.size() > 1 ? m_serverScreens : m_detectedScreens;
    const QSize size = m_view->frameSize();
    const QRect full(0, 0, size.width(), size.height());
    QList<QRect> screens;
    for (const QRect &rect : source) {
        if (full.contains(rect))
            screens.append(rect);
    }
    return screens.size() > 1 ? screens : QList<QRect>();
}

void VncViewerWindow::refreshScreens()
{
    const QList<QRect> screens = availableScreens();
    if (m_screenIndex && !screens.isEmpty() && *m_screenIndex >= screens.size()) {
        // Мониторов стало меньше: выбора больше нет.
        m_screenIndex.reset();
        store(m_screenKey, -1);
    }
    // Пока раскладки нет (смена размера кадра, переподключение) - все экраны, номер
    // сохраняется до новой раскладки.
    m_currentScreen = m_screenIndex && !screens.isEmpty() ? screens.at(*m_screenIndex) : QRect();
    m_panel->setScreens(screens, m_currentScreen);
    m_view->setScreen(m_currentScreen);
    applyScaleMode();
}

void VncViewerWindow::onScreenSelected(const QRect &rect)
{
    const QList<QRect> screens = availableScreens();
    const qsizetype index = rect.isNull() ? -1 : screens.indexOf(rect);
    m_currentScreen = index >= 0 ? rect : QRect();
    if (index >= 0)
        m_screenIndex = int(index);
    else
        m_screenIndex.reset();
    store(m_screenKey, m_screenIndex ? *m_screenIndex : -1);
    m_view->setScreen(m_currentScreen);
    applyScaleMode();
    focusView();
}

// --- Буфер обмена ----------------------------------------------------------------------

void VncViewerWindow::onRemoteClipboard(const QString &text)
{
    if (!m_clipboard || text.isEmpty())
        return;
    m_lastRemoteClip = text;
    m_lastSentClip = text;
    // Буфер хоста сменился: переданных файлов в нём больше нет, вставка передаст их снова.
    m_pushedFiles.clear();
    QGuiApplication::clipboard()->setText(text);
}

void VncViewerWindow::sendLocalClipboard(bool force)
{
    if (!m_worker || !m_connected || !m_clipboard || !m_control)
        return;
    // Файлы в буфере идут на хост файлами, а не списком путей текстом.
    if (!localClipboardFiles().isEmpty())
        return;
    const QString text = QGuiApplication::clipboard()->text();
    if (text.isEmpty() || (!force && (text == m_lastRemoteClip || text == m_lastSentClip)))
        return;
    if (force && text == m_lastRemoteClip)
        return;
    m_lastSentClip = text;
    m_worker->sendClipboard(text);
}

void VncViewerWindow::onLocalClipboardChanged()
{
    // Файлы уходят на хост только по вставке в окне (pasteLocalFiles) или перетаскиванием.
    if (!localClipboardFiles().isEmpty())
        return;
    sendLocalClipboard(false);
}

bool VncViewerWindow::pasteLocalFiles(bool shiftInsert)
{
    if (!m_worker || !m_connected || !m_clipboard || !m_control || !m_filesAvailable)
        return false;
    const QStringList files = localClipboardFiles();
    if (files.isEmpty())
        return false;
    QStringList key = files;
    key.sort();
    // Скопированные с хоста и уже переданные файлы есть в буфере хоста: вставка идёт сразу.
    if (key == m_ownFiles || (key == m_pushedFiles && !m_pushId))
        return false;
    // Передача уже идёт: вставка выполнится после неё.
    if (!m_pushId)
        startPush(files);
    m_pasteAfterPush = shiftInsert;
    return true;
}

void VncViewerWindow::startPush(const QStringList &files)
{
    QStringList key = files;
    key.sort();
    m_pushedFiles = key;
    m_pushId = m_nextTransfer++;
    vnc::TransferStatus status;
    status.id = m_pushId;
    status.push = true;
    onTransferChanged(status);
    m_worker->pushFiles(m_pushId, files);
}

QString VncViewerWindow::dropRefusal() const
{
    if (m_veyon)
        return QStringLiteral("Через Veyon файлы на хост не передаются.");
    if (!m_worker || !m_connected)
        return QStringLiteral("Нет соединения с хостом.");
    if (!m_control)
        return QStringLiteral("В режиме просмотра файлы на хост не передаются: включите управление.");
    if (!m_clipboard)
        return QStringLiteral("Обмен буфером обмена с хостом выключен на панели окна.");
    if (!m_filesAvailable)
        return QStringLiteral("Сервер VNC хоста не принимает файлы: нужен kmsvnc 0.0.6-16 или новее "
                              "и пользователь, вошедший в систему на хосте.");
    if (m_pushId)
        return QStringLiteral("Дождитесь окончания передачи файлов на хост.");
    return {};
}

void VncViewerWindow::dropFiles(const QStringList &files)
{
    if (files.isEmpty())
        return;
    const QString refusal = dropRefusal();
    if (!refusal.isEmpty()) {
        vnc::TransferStatus status;
        status.id = m_nextTransfer++;
        status.push = true;
        status.state = vnc::TransferStatus::Failed;
        status.error = refusal;
        onTransferChanged(status);
        return;
    }
    // Перетаскивание - явная просьба: те же файлы уходят снова, даже если уже были переданы.
    startPush(files);
}

void VncViewerWindow::dragEnterEvent(QDragEnterEvent *event)
{
    // Принимаются любые файлы этого компьютера: если передать нельзя, причину покажет плашка.
    if (!m_closing && !localFiles(event->mimeData()).isEmpty()) {
        event->setDropAction(Qt::CopyAction);
        event->accept();
        return;
    }
    event->ignore();
}

void VncViewerWindow::dragMoveEvent(QDragMoveEvent *event)
{
    if (!m_closing && !localFiles(event->mimeData()).isEmpty()) {
        event->setDropAction(Qt::CopyAction);
        event->accept();
        return;
    }
    event->ignore();
}

void VncViewerWindow::dropEvent(QDropEvent *event)
{
    const QStringList files = localFiles(event->mimeData());
    if (m_closing || files.isEmpty()) {
        event->ignore();
        return;
    }
    event->setDropAction(Qt::CopyAction);
    event->accept();
    dropFiles(files);
}

void VncViewerWindow::onFilesAvailable(bool available)
{
    m_filesAvailable = available;
    if (!available) {
        m_offer.reset();
        if (m_offerToast)
            m_offerToast->hide();
        return;
    }
}

void VncViewerWindow::onFilesOffered(const vnc::FilesOffer &offer)
{
    // Буфер хоста сменился: переданных отсюда файлов в нём больше нет.
    m_pushedFiles.clear();
    if (m_offerToast) {
        m_offerToast->hide();
        m_offerToast->deleteLater();
    }
    if (offer.files <= 0 && offer.dirs <= 0) {
        // Файлов в буфере хоста больше нет (или их не удалось прочитать).
        m_offer.reset();
        if (!offer.error.isEmpty() && m_clipboard && m_control) {
            vnc::TransferStatus status;
            status.id = m_nextTransfer++;
            status.push = false;
            status.state = vnc::TransferStatus::Failed;
            status.error = vnc::filesErrorText(offer.error, offer.name, {});
            onTransferChanged(status);
        }
        return;
    }
    m_offer = offer;
    if (!m_clipboard || !m_control)
        return;
    if (offer.bytes <= AutoFetchBytes) {
        startFetch(offer);
        return;
    }
    auto *toast = new TransferToast(centralWidget());
    m_offerToast = toast;
    m_toastOrder.append(toast);
    connect(toast, &TransferToast::actionClicked, this, [this, toast] {
        toast->hide();
        toast->deleteLater();
        if (m_offer)
            startFetch(*m_offer);
    });
    connect(toast, &TransferToast::dismissed, toast, &QObject::deleteLater);
    connect(toast, &QObject::destroyed, this, [this] { QTimer::singleShot(0, this, [this] { placeToasts(); }); });
    toast->showOffer(offer);
    placeToasts();
}

void VncViewerWindow::startFetch(const vnc::FilesOffer &offer)
{
    if (!m_worker || !m_connected)
        return;
    // Новое копирование на хосте заменяет прежнее: недокачанное отменяется.
    if (m_fetchId)
        m_worker->cancelTransfer(m_fetchId);
    m_fetchId = m_nextTransfer++;
    vnc::TransferStatus status;
    status.id = m_fetchId;
    status.push = false;
    status.files = offer.files;
    status.dirs = offer.dirs;
    status.bytes = offer.bytes;
    onTransferChanged(status);
    m_worker->fetchFiles(m_fetchId, offer.id);
}

TransferToast *VncViewerWindow::toastFor(int id)
{
    if (TransferToast *toast = m_toasts.value(id))
        return toast;
    auto *toast = new TransferToast(centralWidget());
    m_toasts.insert(id, toast);
    m_toastOrder.append(toast);
    connect(toast, &TransferToast::closeClicked, this, [this, id](bool running) {
        if (running && m_worker)
            m_worker->cancelTransfer(id);
        focusView();
    });
    connect(toast, &TransferToast::dismissed, toast, &QObject::deleteLater);
    connect(toast, &QObject::destroyed, this, [this, id] {
        m_toasts.remove(id);
        QTimer::singleShot(0, this, [this] { placeToasts(); });
    });
    return toast;
}

void VncViewerWindow::onTransferChanged(const vnc::TransferStatus &status)
{
    TransferToast *toast = toastFor(status.id);
    toast->showStatus(status);
    placeToasts();
    if (!status.finished())
        return;
    if (status.id == m_pushId) {
        m_pushId = 0;
        const std::optional<bool> paste = std::exchange(m_pasteAfterPush, std::nullopt);
        // Неудачная передача повторится при следующей вставке.
        if (status.state != vnc::TransferStatus::Done) {
            m_pushedFiles.clear();
        } else if (paste) {
            m_view->sendPaste(*paste);
            toast->setDetail(QStringLiteral("%1, %2. Вставлено на хосте.")
                                 .arg(formatTransferCount(status.files, status.dirs), formatTransferBytes(status.bytes)));
        }
    }
    if (status.id == m_fetchId) {
        m_fetchId = 0;
        if (status.state == vnc::TransferStatus::Done) {
            m_offer.reset();
            if (m_clipboard)
                setClipboardFiles(status.paths);
        }
    }
}

void VncViewerWindow::setClipboardFiles(const QStringList &paths)
{
    QList<QUrl> urls;
    QByteArray gnome("copy");
    for (const QString &path : paths) {
        const QUrl url = QUrl::fromLocalFile(QDir::fromNativeSeparators(path));
        urls.append(url);
        gnome += '\n' + url.toEncoded();
    }
    auto *mime = new QMimeData;
    mime->setUrls(urls);
    // Проводник Windows: копировать, а не перемещать; файловые менеджеры GNOME и KDE - то же.
    mime->setData(QStringLiteral("application/x-qt-windows-mime;value=\"Preferred DropEffect\""),
                  QByteArray("\x01\x00\x00\x00", 4));
    mime->setData(QStringLiteral("x-special/gnome-copied-files"), gnome);
    QStringList key;
    for (const QUrl &url : std::as_const(urls))
        key.append(url.toLocalFile());
    key.sort();
    m_ownFiles = key;
    QGuiApplication::clipboard()->setMimeData(mime);
}

void VncViewerWindow::abortTransfers(const QString &reason)
{
    for (auto it = m_toasts.cbegin(); it != m_toasts.cend(); ++it) {
        TransferToast *toast = it.value();
        if (!toast || !toast->isRunning())
            continue;
        vnc::TransferStatus status;
        status.id = it.key();
        status.push = it.key() == m_pushId;
        status.state = vnc::TransferStatus::Failed;
        status.error = reason;
        toast->showStatus(status);
    }
    m_pushId = 0;
    m_fetchId = 0;
    m_pushedFiles.clear();
    m_filesAvailable = false;
    m_offer.reset();
    if (m_offerToast)
        m_offerToast->hide();
    placeToasts();
}

void VncViewerWindow::placeToasts()
{
    auto *stage = centralWidget();
    if (!stage)
        return;
    m_toastOrder.removeIf([](const QPointer<TransferToast> &toast) { return toast.isNull(); });
    // Плашки передач - в правом нижнем углу, новые выше прежних.
    int bottom = stage->height() - 16;
    for (const QPointer<TransferToast> &toast : std::as_const(m_toastOrder)) {
        if (!toast->isVisible())
            continue;
        toast->adjustSize();
        bottom -= toast->height();
        toast->move(qMax(8, stage->width() - toast->width() - 16), qMax(8, bottom));
        toast->raise();
        bottom -= 8;
    }
}

QList<TransferToast *> VncViewerWindow::transferToasts() const
{
    QList<TransferToast *> out;
    for (const QPointer<TransferToast> &toast : m_toastOrder) {
        if (toast && toast->isVisible())
            out.append(toast);
    }
    return out;
}

// --- Снимок ---------------------------------------------------------------------------------

void VncViewerWindow::saveScreenshot()
{
    if (!m_worker)
        return;
    const QRect rect = m_view->sourceRect();
    QImage image;
    {
        QMutexLocker locker(&m_worker->lock());
        if (m_worker->image().isNull())
            return;
        image = m_worker->image().copy(rect);
    }
    const QString stamp = QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss"));
    QString safeHost;
    for (const QChar ch : std::as_const(m_host))
        safeHost.append(ch.isLetterOrNumber() || QStringLiteral("-_.").contains(ch) ? ch : QChar('_'));
    const QString path = QFileDialog::getSaveFileName(this, QStringLiteral("Сохранить снимок экрана"),
                                                      QStringLiteral("vnc-%1-%2.png").arg(safeHost, stamp),
                                                      QStringLiteral("PNG (*.png);;JPEG (*.jpg *.jpeg)"));
    if (!path.isEmpty() && !image.save(path))
        QMessageBox::warning(this, QStringLiteral("Снимок экрана"), QStringLiteral("Не удалось сохранить снимок"));
    focusView();
}

// --- Закрытие -------------------------------------------------------------------------------

void VncViewerWindow::changeEvent(QEvent *event)
{
    QMainWindow::changeEvent(event);
    if (event->type() == QEvent::WindowStateChange)
        m_panel->setFullscreen(windowState() & Qt::WindowFullScreen);
}

void VncViewerWindow::closeEvent(QCloseEvent *event)
{
    m_closing = true;
    m_reconnectTimer->stop();
    m_screenTimer->stop();
    disconnect(QGuiApplication::clipboard(), nullptr, this, nullptr);
    if (!isFullScreen())
        store(QStringLiteral("geometry"), saveGeometry());
    m_view->releaseInput();
    stopWorker();
    auto &registry = windows();
    if (registry.value(m_registryKey) == this)
        registry.remove(m_registryKey);
    QMainWindow::closeEvent(event);
}

QList<QPair<QString, int>> resolutionChoices(int width, int height)
{
    const int autoDivisor = vnc::scaleDivisor(vnc::ScaleAuto, width);
    QList<QPair<QString, int>> choices{
        {QStringLiteral("Авто - %1×%2").arg(width / autoDivisor).arg(height / autoDivisor), vnc::ScaleAuto}};
    for (int divisor = 1; divisor <= vnc::MaxScaleDivisor; ++divisor) {
        const int w = width / divisor;
        const int h = height / divisor;
        if (divisor > 1 && qMin(w, h) < VncViewerWindow::MinResolutionSide)
            break;
        choices.append({divisor == 1 ? QStringLiteral("Исходное - %1×%2").arg(w).arg(h)
                                     : QStringLiteral("%1×%2").arg(w).arg(h),
                        divisor});
    }
    return choices;
}

VncViewerWindow *findVncViewer(const QString &iid)
{
    return windows().value(iid).data();
}

void VncViewerWindow::setHostInfo(HostInfoStore *store)
{
    if (!store || m_iid.isEmpty())
        return;
    m_hostInfo = store;
    connect(store, &HostInfoStore::updated, this, [this](const QString &iid) {
        if (iid.isEmpty() || iid == m_iid)
            updateUserInfo();
    });
    m_userInfoTimer = new QTimer(this);
    m_userInfoTimer->setInterval(UserInfoPollMs);
    connect(m_userInfoTimer, &QTimer::timeout, this, &VncViewerWindow::requestUserInfo);
    m_userInfoTimer->start();
    updateUserInfo();
    requestUserInfo();
}

void VncViewerWindow::requestUserInfo()
{
    // Без проверки статуса: хост может не пинговаться списком.
    if (m_hostInfo)
        m_hostInfo->request(m_iid, true);
}

void VncViewerWindow::updateUserInfo()
{
    if (!m_hostInfo)
        return;
    const QJsonObject info = m_hostInfo->info(m_iid);
    if (!info.isEmpty())
        m_panel->setUser(info.value(QStringLiteral("user")).toString(), info.value(QStringLiteral("user_full")).toString(),
                         info.value(QStringLiteral("login_time")).toString());
}

VncViewerWindow *openVncViewer(CoreConnection *connection, const QString &iid, const QString &name,
                               const QString &host, bool control, HostInfoStore *hostInfo, bool veyon)
{
    const QString key = viewerKey(iid, host, veyon);
    if (VncViewerWindow *window = windows().value(key).data()) {
        window->setControl(control);
        if (window->isMinimized())
            window->showNormal();
        window->raise();
        window->activateWindow();
        return window;
    }
    auto *window = new VncViewerWindow(connection, iid, name, host, control, veyon);
    window->setHostInfo(hostInfo);
    windows().insert(key, window);
    window->show();
    return window;
}

VncViewerWindow *openInstallerViewer(CoreConnection *connection, const QString &iid, const QString &name,
                                     const QString &host, quint16 port, const QString &password, bool recoveryScreen)
{
    const QString key = installerKey(iid, host);
    if (VncViewerWindow *window = windows().value(key).data()) {
        // Окно консоли Recovery само переходит к экрану установщика этого хоста.
        if ((window->host() == host && window->port() == port && window->isRecoveryScreen() == recoveryScreen)
            || (recoveryScreen && window->isRecoveryConsole())) {
            if (recoveryScreen && !window->isConnected())
                window->manualReconnect();
            if (window->isMinimized())
                window->showNormal();
            window->raise();
            window->activateWindow();
            return window;
        }
        // Новый запуск установщика (другой адрес или порт): прежнее окно закрывается.
        window->close();
    }
    auto *window = new VncViewerWindow(connection, iid, name, host, true, false,
                                       VncViewerWindow::Direct{port, password, recoveryScreen});
    windows().insert(key, window);
    window->show();
    return window;
}

VncViewerWindow *openRecoveryConsole(CoreConnection *connection, const QString &iid, const QString &name,
                                     const QString &host)
{
    const QString key = installerKey(iid, host);
    if (VncViewerWindow *window = windows().value(key).data()) {
        if (window->isRecoveryScreen()) {
            if (!window->isConnected())
                window->manualReconnect();
            if (window->isMinimized())
                window->showNormal();
            window->raise();
            window->activateWindow();
            return window;
        }
        window->close();
    }
    VncViewerWindow::Direct direct;
    direct.port = recovery::consolePort;
    direct.console = true;
    auto *window = new VncViewerWindow(connection, iid, name, host, true, false, direct);
    windows().insert(key, window);
    window->show();
    return window;
}

void closeAllVncViewers()
{
    const auto list = windows().values();
    for (const QPointer<VncViewerWindow> &window : list) {
        if (window)
            window->close();
    }
    windows().clear();
    vnc::VncViewerWorker::waitForAll(3000);
}

} // namespace dno
