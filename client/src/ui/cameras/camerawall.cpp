#include "ui/cameras/camerawall.h"
#include <QDateTime>
#include <QGridLayout>
#include <QLinearGradient>
#include <QMouseEvent>
#include <QPainter>
#include <QQuickWidget>
#include <QSet>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>

namespace dno {

namespace {

const QString OverlayLeft = QStringLiteral("#dc0c1118");
const QString OverlayMiddle = QStringLiteral("#14495b73");
const QString OverlayRight = QStringLiteral("#00495b73");
const QString OverlayText = QStringLiteral("#e5eaf0");
const QString OverlayRecording = QStringLiteral("#ff6969");
const QString OverlayOutline = QStringLiteral("#b0000000");
constexpr int OverlayPadding = 8;

const QString FlatToolButtonQss = QStringLiteral(
    "QToolButton { padding: 0; margin: 0; border: 1px solid transparent; border-radius: 4px; background: transparent; }"
    "QToolButton:hover { background: palette(midlight); border: 1px solid palette(mid); }"
    "QToolButton:pressed { background: palette(midlight); border: 1px solid palette(highlight); }"
    "QToolButton:checked { background: palette(midlight); border: 1px solid palette(highlight); }"
    "QToolButton:disabled { background: transparent; border: 1px solid transparent; }");

double now()
{
    return QDateTime::currentMSecsSinceEpoch() / 1000.0;
}

void paintLabel(QPainter &painter, const QRect &rect, const QString &text, bool recording)
{
    // Подпись с горизонтальной градиентной подложкой и тонким контуром текста.
    QLinearGradient gradient(rect.left(), 0, rect.right() + 1, 0);
    gradient.setColorAt(0, QColor(OverlayLeft));
    gradient.setColorAt(0.5, QColor(OverlayMiddle));
    gradient.setColorAt(0.75, QColor(OverlayRight));
    gradient.setColorAt(1, QColor(OverlayRight));
    painter.fillRect(rect, gradient);
    const QRect textRect = rect.adjusted(OverlayPadding, 0, -OverlayPadding, 0);
    const int alignment = Qt::AlignLeft | Qt::AlignVCenter;
    const QString elided = painter.fontMetrics().elidedText(text, Qt::ElideRight,
                                                            std::max(0, rect.width() - OverlayPadding * 2));
    painter.setPen(QColor(OverlayOutline));
    for (int dx = -1; dx <= 1; ++dx) {
        for (int dy = -1; dy <= 1; ++dy) {
            if (dx || dy)
                painter.drawText(textRect.translated(dx, dy), alignment, elided);
        }
    }
    painter.setPen(QColor(recording ? OverlayRecording : OverlayText));
    painter.drawText(textRect, alignment, elided);
}

} // namespace

const QList<int> &cameraViewModes()
{
    static const QList<int> modes = {0, 1, 4, 6, CameraFocusLayout, 9, 16};
    return modes;
}

const QList<int> &cameraGridModes()
{
    static const QList<int> modes = {4, 6, CameraFocusLayout, 9, 16};
    return modes;
}

const QList<QList<int>> &cameraLayout(int mode)
{
    static const QHash<int, QList<QList<int>>> layouts = [] {
        QHash<int, QList<QList<int>>> result;
        for (int count : {1, 4, 9, 16}) {
            const int side = int(std::sqrt(double(count)));
            QList<QList<int>> cells;
            for (int index = 0; index < count; ++index)
                cells.append({index / side, index % side, 1, 1});
            result.insert(count, cells);
        }
        QList<QList<int>> six;
        for (int index = 0; index < 6; ++index)
            six.append({index / 3, index % 3, 1, 1});
        result.insert(6, six);
        result.insert(CameraFocusLayout, {{1, 1, 2, 2}, {0, 0, 1, 1}, {0, 1, 1, 1}, {0, 2, 1, 1}, {1, 0, 1, 1}, {2, 0, 1, 1}});
        return result;
    }();
    static const QList<QList<int>> none;
    const auto it = layouts.find(mode);
    return it == layouts.end() ? none : *it;
}

QString formatDuration(double seconds)
{
    if (!std::isfinite(seconds) || seconds < 0)
        return QStringLiteral("нет данных");
    if (seconds == 0)
        return QStringLiteral("0 с");
    if (seconds < 60) {
        const double rounded = std::round(seconds * 10) / 10;
        if (rounded < 60)
            return QString::number(rounded, 'g', 6).replace(QLatin1Char('.'), QLatin1Char(',')) + QStringLiteral(" с");
        seconds = rounded;
    }
    qint64 total = qint64(seconds);
    QStringList parts;
    const QList<QPair<int, QString>> units = {{86400, QStringLiteral("д")}, {3600, QStringLiteral("ч")},
                                              {60, QStringLiteral("мин")}, {1, QStringLiteral("с")}};
    for (const auto &[size, unit] : units) {
        const qint64 count = total / size;
        total %= size;
        if (count)
            parts.append(QStringLiteral("%1 %2").arg(count).arg(unit));
    }
    return parts.isEmpty() ? QStringLiteral("0 с") : parts.join(QLatin1Char(' '));
}

void paintCameraOverlay(QPainter &painter, const QRect &rect, const QString &caption, const QString &recordingText,
                        bool recording, const QString &message)
{
    if (!message.isEmpty()) {
        painter.setPen(QColor(OverlayText));
        painter.drawText(rect.adjusted(8, 8, -8, -8), Qt::AlignCenter | Qt::TextWordWrap, message);
    }
    const int height = painter.fontMetrics().height() + 10;
    if (!caption.isEmpty())
        paintLabel(painter, QRect(rect.left(), rect.top(), rect.width(), height), caption, false);
    if (!recordingText.isEmpty())
        paintLabel(painter, QRect(rect.left(), std::max(rect.top(), rect.bottom() + 1 - height), rect.width(), height),
                   recordingText, recording);
}

QSize cameraFitSize(QSize source, QSize tile)
{
    // Вписать исходник в плитку с сохранением пропорций (с увеличением при нужде).
    if (source.width() <= 0 || source.height() <= 0)
        return {1, 1};
    const double scale = std::min(double(std::max(1, tile.width())) / source.width(),
                                  double(std::max(1, tile.height())) / source.height());
    return {std::max(1, int(std::round(source.width() * scale))), std::max(1, int(std::round(source.height() * scale)))};
}

// --- Кнопка добавления ------------------------------------------------------------------

void CameraAddButton::paintEvent(QPaintEvent *event)
{
    QToolButton::paintEvent(event);
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    const QColor color = underMouse() ? palette().buttonText().color() : QColor(QStringLiteral("#e5eaf0"));
    painter.setPen(QPen(color, 2.5, Qt::SolidLine, Qt::RoundCap));
    const double x = width() / 2.0;
    const double y = height() / 2.0;
    painter.drawLine(QPointF(x - 11, y), QPointF(x + 11, y));
    painter.drawLine(QPointF(x, y - 11), QPointF(x, y + 11));
}

// --- Поверхность кадра ------------------------------------------------------------------

CameraSurface::CameraSurface(QWidget *parent) : QWidget(parent)
{
    setMinimumSize(80, 45);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    m_addButton = new CameraAddButton(this);
    m_addButton->setFixedSize(52, 52);
    m_addButton->setStyleSheet(FlatToolButtonQss
                               + QStringLiteral("QToolButton { color: #e5eaf0; border: 1px solid #536170; border-radius: 8px; }"
                                                "QToolButton:hover { color: palette(button-text); }"));
    m_addButton->setToolTip(QStringLiteral("Добавить камеру"));
    m_addButton->setAccessibleName(QStringLiteral("Добавить камеру"));
    connect(m_addButton, &QToolButton::clicked, this, &CameraSurface::chooseRequested);
    layout->addWidget(m_addButton, 0, Qt::AlignCenter);
    if (cameraGpuOutputAvailable()) {
        // Видео (Qt Quick) и подписи - дочерний виджет под кнопкой добавления; мышь проходит к поверхности.
        m_video = new CameraVideoWidget(this);
        m_video->setOverlay([this](QPainter &painter) { paintOverlay(painter); });
        m_video->lower();
        connect(m_video, &CameraVideoWidget::failed, this, &CameraSurface::dropGpuOutput);
    }
}

void CameraSurface::dropGpuOutput()
{
    if (!m_video)
        return;
    m_video->hide();
    m_video->deleteLater();
    m_video = nullptr;
    m_hasFrame = !m_pixmap.isNull();
    update();
}

void CameraSurface::refresh()
{
    update();
    if (m_video)
        m_video->updateOverlay();
}

void CameraSurface::setCamera(const CameraInfo *camera)
{
    m_empty = camera == nullptr;
    m_caption = camera ? camera->caption : QString();
    m_recordingState.clear();
    m_recordingElapsed.clear();
    m_addButton->setVisible(m_empty);
    clear(camera ? QStringLiteral("Подключение…") : QString());
    setToolTip(camera ? m_caption : QStringLiteral("Добавить камеру"));
}

void CameraSurface::setRecording(const QString &state, const QString &elapsed)
{
    if (state == m_recordingState && elapsed == m_recordingElapsed)
        return;
    m_recordingState = state;
    m_recordingElapsed = elapsed;
    refresh();
}

QString CameraSurface::recordingText() const
{
    if (m_recordingState.isEmpty() || m_recordingState == QStringLiteral("Ожидание"))
        return {};
    return m_recordingElapsed.isEmpty() ? m_recordingState
                                        : QStringLiteral("%1 • %2").arg(m_recordingState, m_recordingElapsed);
}

void CameraSurface::clear(const QString &message)
{
    m_pixmap = QPixmap();
    m_hasFrame = false;
    m_message = message;
    m_stale = false;
    if (m_video) {
        m_video->clearPicture();
        m_video->setDimmed(false);
    }
    refresh();
}

void CameraSurface::setFrame(const CameraPicture &picture, QSize sourceSize, const QString &message, bool stale)
{
    if (!picture.isNull()) {
        if (m_video && picture.frame.isValid()) {
            m_pixmap = QPixmap();
            m_video->setPicture(picture);
            m_hasFrame = m_video->hasPicture();
        } else if (!picture.image.isNull()) {
            // Изображение (вывод без Qt Quick или переход на него) рисуется и при выводе Qt Quick:
            // слоем подписей. Кадр декодера без вывода Qt Quick не показывается, следующий придёт изображением.
            if (m_video)
                m_video->clearPicture();
            m_pixmap = QPixmap::fromImage(picture.image);
            m_sourceSize = sourceSize.isValid() && !sourceSize.isEmpty() ? sourceSize : picture.image.size();
            m_hasFrame = true;
        }
    }
    const bool changed = message != m_message || stale != m_stale;
    m_message = message;
    m_stale = stale;
    if (m_video) {
        m_video->setDimmed(stale);
        if (changed)
            m_video->updateOverlay();
    } else {
        update();
    }
}

void CameraSurface::paintPixmap(QPainter &painter)
{
    if (m_pixmap.isNull())
        return;
    const double dpr = devicePixelRatioF();
    const QSize fitted = cameraFitSize(m_sourceSize, QSize(int(std::round(width() * dpr)), int(std::round(height() * dpr))));
    QRect target(0, 0, int(std::round(fitted.width() / dpr)), int(std::round(fitted.height() / dpr)));
    target.moveCenter(rect().center());
    painter.setRenderHint(QPainter::SmoothPixmapTransform);
    painter.setOpacity(m_stale ? 0.4 : 1.0);
    painter.drawPixmap(target, m_pixmap);
    painter.setOpacity(1.0);
}

void CameraSurface::paintOverlay(QPainter &painter)
{
    if (m_empty)
        return;
    if (m_video)
        paintPixmap(painter);
    painter.setFont(font());
    paintCameraOverlay(painter, rect(), m_caption, recordingText(), m_recordingState == QStringLiteral("Запись"),
                       !m_hasFrame || m_stale ? m_message : QString());
}

void CameraSurface::paintEvent(QPaintEvent *)
{
    if (m_video)
        return;  // поверхность целиком закрыта выводом Qt Quick
    QPainter painter(this);
    painter.fillRect(rect(), QColor(QStringLiteral("#10151c")));
    if (m_empty)
        return;
    paintPixmap(painter);
    paintOverlay(painter);
}

void CameraSurface::resizeEvent(QResizeEvent *event)
{
    QWidget::resizeEvent(event);
    if (m_video)
        m_video->setGeometry(rect());
    emit resized();
}

void CameraSurface::mouseDoubleClickEvent(QMouseEvent *event)
{
    if (event->button() == Qt::LeftButton && !m_empty)
        emit activated();
    QWidget::mouseDoubleClickEvent(event);
}

// --- Плитка ------------------------------------------------------------------------------

CameraTile::CameraTile(int index, QWidget *parent) : QFrame(parent), m_index(index)
{
    setFrameShape(QFrame::StyledPanel);
    setMinimumSize(90, 65);
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    m_surface = new CameraSurface(this);
    connect(m_surface, &CameraSurface::chooseRequested, this, [this] { emit chooseRequested(m_index); });
    m_surface->setToolTip(QStringLiteral("Двойной щелчок - развернуть камеру / вернуться к сетке"));
    connect(m_surface, &CameraSurface::activated, this, [this] { emit activated(m_iid); });
    m_surface->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_surface, &QWidget::customContextMenuRequested, this,
            [this](const QPoint &pos) { emit menuRequested(m_index, m_surface->mapToGlobal(pos)); });
    layout->addWidget(m_surface, 1);
}

void CameraTile::configure(const QList<CameraInfo> &cameras, const QString &iid)
{
    m_iid = iid;
    const auto it = std::find_if(cameras.begin(), cameras.end(), [&](const CameraInfo &c) { return c.iid == iid; });
    m_surface->setCamera(it == cameras.end() ? nullptr : &*it);
}

// --- Стена -------------------------------------------------------------------------------

CameraWall::CameraWall(QWidget *parent) : QWidget(parent)
{
    m_resizeTimer = new QTimer(this);
    m_resizeTimer->setSingleShot(true);
    m_resizeTimer->setInterval(100);
    connect(m_resizeTimer, &QTimer::timeout, this, &CameraWall::visibleChanged);
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    m_grid = new QGridLayout();
    m_grid->setSpacing(4);
    layout->addLayout(m_grid, 1);
    if (cameraGpuOutputAvailable()) {
        // Окно с дочерним виджетом Qt Quick рисуется через QRhi. Плитки появляются после показа окна
        // (список камер приходит от ядра), и первая из них заставила бы Qt пересоздать окно другого
        // типа: на экране оно мигало. Скрытый виджет Qt Quick с самого начала задаёт окну тип QRhi.
        auto *anchor = new QQuickWidget(this);
        anchor->setAttribute(Qt::WA_TransparentForMouseEvents);
        anchor->hide();
    }
}

void CameraWall::restorePresets(const QVariant &presetsValue, const QVariant &pagesValue)
{
    // Независимые раскладки по режимам; повреждённые записи пропускаются.
    m_assignments.clear();
    m_pages.clear();
    const QList<int> modes = {1, 4, 6, CameraFocusLayout, 9, 16};
    if (presetsValue.canConvert<QVariantMap>()) {
        const QVariantMap presets = presetsValue.toMap();
        for (int mode : modes) {
            const int count = int(cameraLayout(mode).size());
            const QVariant savedValue = presets.value(QString::number(mode));
            if (savedValue.typeId() != QMetaType::QVariantMap)
                continue;
            const QVariantMap saved = savedValue.toMap();
            QList<int> pagesOrder;
            for (auto it = saved.begin(); it != saved.end(); ++it) {
                const QString &page = it.key();
                bool numeric = !page.isEmpty() && page.size() <= 5
                               && std::all_of(page.begin(), page.end(), [](QChar c) { return c.isDigit(); });
                // Ячейки - список строк: QVariantList (запись PySide6) или QStringList.
                const int listType = it.value().typeId();
                if (!numeric || page.toInt() > 65535
                    || (listType != QMetaType::QVariantList && listType != QMetaType::QStringList))
                    continue;
                QStringList cells;
                const QVariantList list = it.value().toList();
                for (int index = 0; index < count; ++index)
                    cells.append(index < list.size() && list[index].typeId() == QMetaType::QString ? list[index].toString()
                                                                                                    : QString());
                m_assignments.insert(key(mode, page.toInt()), cells);
                pagesOrder.append(page.toInt());
            }
            std::sort(pagesOrder.begin(), pagesOrder.end());
            QSet<QString> occupied;
            for (int page : pagesOrder) {
                QStringList &cells = m_assignments[key(mode, page)];
                for (QString &iid : cells) {
                    if (occupied.contains(iid))
                        iid.clear();
                    else if (!iid.isEmpty())
                        occupied.insert(iid);
                }
            }
        }
    }
    if (pagesValue.canConvert<QVariantMap>()) {
        const QVariantMap pages = pagesValue.toMap();
        for (int mode : modes) {
            const QVariant page = pages.value(QString::number(mode), 0);
            bool ok = false;
            const int value = page.toInt(&ok);
            if (ok && (page.typeId() == QMetaType::Int || page.typeId() == QMetaType::LongLong) && value >= 0 && value <= 65535)
                m_pages.insert(mode, value);
        }
    }
}

QVariantMap CameraWall::presets() const
{
    QVariantMap result;
    for (int mode : {1, 4, 6, CameraFocusLayout, 9, 16})
        result.insert(QString::number(mode), QVariantMap());
    for (auto it = m_assignments.begin(); it != m_assignments.end(); ++it) {
        const QString mode = it.key().section(QLatin1Char(':'), 0, 0);
        QVariantMap pages = result.value(mode).toMap();
        // Как у записи PySide6: список значений, а не QStringList.
        QVariantList cells;
        for (const QString &iid : it.value())
            cells.append(iid);
        pages.insert(it.key().section(QLatin1Char(':'), 1, 1), cells);
        result.insert(mode, pages);
    }
    return result;
}

QVariantMap CameraWall::pages() const
{
    QVariantMap result;
    for (auto it = m_pages.begin(); it != m_pages.end(); ++it)
        result.insert(QString::number(it.key()), it.value());
    return result;
}

void CameraWall::setSingleCamera(const QString &iid)
{
    // Выбранная в списке или развёрнутая камера занимает первый пресет одиночного режима.
    const bool changed = m_assignments.value(key(1, 0)) != QStringList{iid};
    for (auto it = m_assignments.begin(); it != m_assignments.end(); ++it) {
        if (it.key().startsWith(QLatin1String("1:")) && it.key() != key(1, 0)) {
            for (QString &value : it.value()) {
                if (value == iid)
                    value.clear();
            }
        }
    }
    m_assignments.insert(key(1, 0), {iid});
    m_pages.insert(1, 0);
    if (m_mode == 1) {
        m_page = 0;
        rebuild();
    }
    if (changed)
        emit presetsChanged();
}

void CameraWall::configure(const QList<CameraInfo> &cameras, int mode, const QString &anchor)
{
    m_cameras = cameras;
    m_mode = mode;
    m_count = int(cameraLayout(mode).size());
    m_page = std::min(m_pages.value(mode, 0), pageCount(mode) - 1);
    m_pages.insert(mode, m_page);
    if (!anchor.isEmpty() && mode == 1) {
        setSingleCamera(anchor);
        return;
    }
    rebuild();
}

void CameraWall::rebuild()
{
    for (CameraTile *tile : std::as_const(m_tiles)) {
        m_grid->removeWidget(tile);
        tile->hide();
        tile->deleteLater();
    }
    m_tiles.clear();
    for (int i = 0; i < 4; ++i) {
        m_grid->setRowStretch(i, 0);
        m_grid->setColumnStretch(i, 0);
    }
    const QList<QList<int>> &cells = cameraLayout(m_mode);
    QStringList &assignments = m_assignments[key(m_mode, m_page)];
    while (assignments.size() < m_count)
        assignments.append(QString());
    QSet<QString> valid;
    for (const CameraInfo &camera : std::as_const(m_cameras))
        valid.insert(camera.iid);
    for (QString &iid : assignments) {
        if (!valid.contains(iid))
            iid.clear();
    }
    int rows = 0;
    int columns = 0;
    for (int index = 0; index < cells.size(); ++index) {
        const QList<int> &cell = cells[index];
        auto *tile = new CameraTile(index, this);
        tile->configure(m_cameras, assignments[index]);
        connect(tile, &CameraTile::chooseRequested, this, &CameraWall::chooseRequested);
        connect(tile, &CameraTile::activated, this, &CameraWall::focusRequested);
        connect(tile, &CameraTile::menuRequested, this, &CameraWall::menuRequested);
        connect(tile->surface(), &CameraSurface::resized, m_resizeTimer, qOverload<>(&QTimer::start));
        m_grid->addWidget(tile, cell[0], cell[1], cell[2], cell[3]);
        m_tiles.append(tile);
        rows = std::max(rows, cell[0] + cell[2]);
        columns = std::max(columns, cell[1] + cell[3]);
    }
    for (int i = 0; i < rows; ++i)
        m_grid->setRowStretch(i, 1);
    for (int i = 0; i < columns; ++i)
        m_grid->setColumnStretch(i, 1);
    emit visibleChanged();
    // Новые плитки получают окончательную геометрию после раскладки.
    m_resizeTimer->start();
}

void CameraWall::resizeEvent(QResizeEvent *event)
{
    QWidget::resizeEvent(event);
    m_resizeTimer->start();
}

bool CameraWall::event(QEvent *event)
{
    if (event->type() == QEvent::DevicePixelRatioChange && m_resizeTimer)
        m_resizeTimer->start();
    return QWidget::event(event);
}

QHash<QString, QSize> CameraWall::previewSizes(QSize maximum) const
{
    // Отдельный физический предел каждой плитки, включая смешанную сетку.
    QHash<QString, QSize> result;
    for (CameraTile *tile : m_tiles) {
        if (tile->iid().isEmpty())
            continue;
        const double dpr = tile->surface()->devicePixelRatioF();
        result.insert(tile->iid(), QSize(std::min(maximum.width(), std::max(1, int(std::round(tile->surface()->width() * dpr)))),
                                         std::min(maximum.height(), std::max(1, int(std::round(tile->surface()->height() * dpr))))));
    }
    return result;
}

int CameraWall::pageCount(int mode) const
{
    const int count = int(cameraLayout(mode).size());
    QSet<QString> valid;
    for (const CameraInfo &camera : m_cameras)
        valid.insert(camera.iid);
    int occupied = 1;
    for (auto it = m_assignments.begin(); it != m_assignments.end(); ++it) {
        if (it.key().section(QLatin1Char(':'), 0, 0).toInt() != mode)
            continue;
        if (std::any_of(it.value().begin(), it.value().end(), [&](const QString &iid) { return valid.contains(iid); }))
            occupied = std::max(occupied, it.key().section(QLatin1Char(':'), 1, 1).toInt() + 1);
    }
    return std::max({occupied, (int(m_cameras.size()) + count - 1) / std::max(1, count), 1});
}

bool CameraWall::canMove(int delta) const
{
    return m_page + delta >= 0 && m_page + delta < pageCount(m_mode);
}

void CameraWall::move(int delta)
{
    if (!canMove(delta))
        return;
    m_page += delta;
    m_pages.insert(m_mode, m_page);
    rebuild();
}

QList<CameraInfo> CameraWall::availableCameras(int index) const
{
    // Камеры, не занятые в других ячейках и на других страницах этой раскладки.
    QSet<QString> occupied;
    for (auto it = m_assignments.begin(); it != m_assignments.end(); ++it) {
        if (it.key().section(QLatin1Char(':'), 0, 0).toInt() != m_mode)
            continue;
        const int page = it.key().section(QLatin1Char(':'), 1, 1).toInt();
        for (int slot = 0; slot < it.value().size(); ++slot) {
            if (!it.value()[slot].isEmpty() && (page != m_page || slot != index))
                occupied.insert(it.value()[slot]);
        }
    }
    QList<CameraInfo> result;
    for (const CameraInfo &camera : m_cameras) {
        if (!occupied.contains(camera.iid))
            result.append(camera);
    }
    return result;
}

void CameraWall::choose(int index, const QString &iid)
{
    if (index < 0 || index >= m_tiles.size())
        return;
    if (!iid.isEmpty()) {
        const QList<CameraInfo> available = availableCameras(index);
        if (std::none_of(available.begin(), available.end(), [&](const CameraInfo &c) { return c.iid == iid; }))
            return;
    }
    m_tiles[index]->configure(m_cameras, iid);
    m_assignments[key(m_mode, m_page)][index] = iid;
    emit visibleChanged();
}

QList<CameraInfo> CameraWall::visibleCameras() const
{
    QSet<QString> ids;
    for (CameraTile *tile : m_tiles) {
        if (!tile->iid().isEmpty())
            ids.insert(tile->iid());
    }
    QList<CameraInfo> result;
    for (const CameraInfo &camera : m_cameras) {
        if (ids.contains(camera.iid))
            result.append(camera);
    }
    return result;
}

void CameraWall::updateFrame(const QString &iid, const CameraPicture &picture, QSize sourceSize, double received,
                             const QString &state)
{
    const double age = received > 0 ? std::max(0.0, now() - received) : 0.0;
    const bool stale = received > 0 && (age > 3 || state != QStringLiteral("Прямой эфир"));
    const QString message = stale ? QStringLiteral("Нет новых кадров: %1\n%2").arg(formatDuration(age), state) : state;
    for (CameraTile *tile : std::as_const(m_tiles)) {
        if (tile->iid() != iid)
            continue;
        if (received <= 0)
            tile->surface()->clear(state);
        else
            tile->surface()->setFrame(picture, sourceSize, message, stale);
        // Подсказка меняется редко, а кадров до 25 в секунду на плитку: без сравнения Qt каждый раз
        // рассылал бы событие смены подсказки.
        const QString tip = tile->surface()->caption() + QLatin1Char('\n') + message
                            + QStringLiteral("\nДвойной щелчок - развернуть / вернуться\n"
                                             "Правая кнопка - управление камерой");
        if (tile->surface()->toolTip() != tip)
            tile->surface()->setToolTip(tip);
    }
}

QRhi *CameraWall::videoRhi() const
{
    for (CameraTile *tile : m_tiles) {
        if (CameraVideoWidget *video = tile->surface()->video()) {
            if (QRhi *rhi = video->rhi())
                return rhi;
        }
    }
    return nullptr;
}

void CameraWall::updateRecording(const QString &iid, const QString &state, const QString &elapsed)
{
    for (CameraTile *tile : std::as_const(m_tiles)) {
        if (tile->iid() == iid)
            tile->surface()->setRecording(state, elapsed);
    }
}

} // namespace dno
