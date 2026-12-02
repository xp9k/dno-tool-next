#include "ui/tools/resourcemonitor.h"
#include "core/coreconnection.h"

#include <QApplication>
#include <QCloseEvent>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QKeyEvent>
#include <QLabel>
#include <QLayout>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPainter>
#include <QProgressBar>
#include <QPushButton>
#include <QScrollBar>
#include <QSizeGrip>
#include <QStackedLayout>
#include <QStyle>
#include <QStyledItemDelegate>
#include <QTabWidget>
#include <QTableWidget>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>

#include <cmath>
#include <functional>

namespace dno {

namespace {

constexpr int RefreshIntervalMs = 1000;
constexpr int LoadRole = Qt::UserRole + 1;
const QString NoData = QStringLiteral("нет данных");

std::optional<double> number(const QJsonValue &value)
{
    // Только конечное неотрицательное значение метрики.
    if (!value.isDouble())
        return std::nullopt;
    const double result = value.toDouble();
    if (!std::isfinite(result) || result < 0)
        return std::nullopt;
    return result;
}

QString fmtNumber(const QJsonValue &value, int decimals = 0)
{
    const std::optional<double> parsed = number(value);
    if (!parsed)
        return NoData;
    // Разряды через неразрывный пробел, дробная часть через запятую без хвостовых нулей.
    QString text = QString::number(*parsed, 'f', decimals);
    QString integer = text.section(QLatin1Char('.'), 0, 0);
    QString fraction = decimals ? text.section(QLatin1Char('.'), 1) : QString();
    for (int pos = int(integer.size()) - 3; pos > 0; pos -= 3)
        integer.insert(pos, QChar(0x00A0));
    while (fraction.endsWith(QLatin1Char('0')))
        fraction.chop(1);
    return fraction.isEmpty() ? integer : integer + QLatin1Char(',') + fraction;
}

QString fmtBytes(const QJsonValue &value)
{
    std::optional<double> size = number(value);
    if (!size)
        return NoData;
    const QStringList units = {QStringLiteral("Б"), QStringLiteral("КБ"), QStringLiteral("МБ"), QStringLiteral("ГБ"),
                               QStringLiteral("ТБ"), QStringLiteral("ПБ")};
    double current = *size;
    for (int index = 0; index < units.size(); ++index) {
        if (current < 1024 || index == units.size() - 1)
            return QStringLiteral("%1 %2").arg(fmtNumber(current, index == 0 ? 0 : 1), units.at(index));
        current /= 1024;
    }
    return NoData;
}

QString fmtMegapixels(const QJsonValue &value)
{
    const std::optional<double> parsed = number(value);
    return parsed ? QStringLiteral("%1 МП").arg(fmtNumber(*parsed / 1'000'000, 1)) : NoData;
}

QString fmtMemMb(const QJsonValue &value)
{
    const std::optional<double> parsed = number(value);
    return parsed ? fmtBytes(*parsed * 1048576) : NoData;
}

QString fmtDuration(const QJsonValue &value)
{
    // Длительность с точностью коротких операций (мс до секунды).
    const std::optional<double> parsed = number(value);
    if (!parsed)
        return NoData;
    double seconds = *parsed;
    if (seconds == 0)
        return QStringLiteral("0 с");
    if (seconds < 1) {
        const qint64 ms = std::llround(seconds * 1000);
        return ms < 1000 ? QStringLiteral("%1 мс").arg(ms) : QStringLiteral("1 с");
    }
    if (seconds < 60) {
        const double rounded = std::round(seconds * 10) / 10;
        if (rounded < 60)
            return QString::number(rounded, 'g', 6).replace(QLatin1Char('.'), QLatin1Char(',')) + QStringLiteral(" с");
        seconds = rounded;
    }
    qint64 total = qint64(seconds);
    QStringList parts;
    for (const auto &[size, unit] : QList<QPair<int, QString>>{{86400, QStringLiteral("д")}, {3600, QStringLiteral("ч")},
                                                               {60, QStringLiteral("мин")}, {1, QStringLiteral("с")}}) {
        const qint64 count = total / size;
        total %= size;
        if (count)
            parts.append(QStringLiteral("%1 %2").arg(count).arg(unit));
    }
    return parts.isEmpty() ? QStringLiteral("0 с") : parts.join(QLatin1Char(' '));
}

QString fmtLoad(const QJsonObject &stats)
{
    // Занятость пула: лимит из настройки и отдельно резерв для кнопок.
    QString text = QStringLiteral("%1 / %2").arg(fmtNumber(stats.value(QStringLiteral("active"))),
                                                fmtNumber(stats.value(QStringLiteral("max_workers"))));
    const double reserved = stats.value(QStringLiteral("interactive_reserved")).toDouble();
    return reserved ? text + QStringLiteral(" +") + fmtNumber(reserved) : text;
}

const QHash<QString, QString> &errorLabels()
{
    static const QHash<QString, QString> labels = {
        {QStringLiteral("offline"), QStringLiteral("Хост недоступен")},
        {QStringLiteral("unavailable"), QStringLiteral("Источник недоступен")},
        {QStringLiteral("auth_failed"), QStringLiteral("Ошибки аутентификации")},
        {QStringLiteral("timeout"), QStringLiteral("Таймауты")},
        {QStringLiteral("protocol_error"), QStringLiteral("Ошибки протокола")},
        {QStringLiteral("unsupported"), QStringLiteral("Не поддерживается")},
        {QStringLiteral("busy"), QStringLiteral("Источник занят")},
        {QStringLiteral("cancelled"), QStringLiteral("Отменено")},
    };
    return labels;
}

const QHash<int, QString> &veyonErrorLabels()
{
    static const QHash<int, QString> labels = {
        {1, QStringLiteral("Неверные данные")},
        {2, QStringLiteral("Соединение закрыто")},
        {3, QStringLiteral("Неизвестное действие")},
        {4, QStringLiteral("Неверные учётные данные")},
        {5, QStringLiteral("Метод аутентификации недоступен")},
        {6, QStringLiteral("Ошибка аутентификации")},
        {7, QStringLiteral("Превышен лимит подключений")},
        {8, QStringLiteral("Таймаут подключения")},
        {10, QStringLiteral("Экран недоступен")},
        {11, QStringLiteral("Ошибка кодирования кадра")},
        {12, QStringLiteral("Несовпадение протокола")},
    };
    return labels;
}

QList<QPair<QString, QString>> errorRows(const QJsonValue &errors)
{
    // Известные ошибки локализуются, произвольные строки источника не выводятся.
    QList<QPair<QString, QString>> rows;
    if (!errors.isObject())
        return rows;
    const QJsonObject object = errors.toObject();
    QStringList keys = object.keys();
    std::sort(keys.begin(), keys.end());
    for (const QString &code : keys) {
        QString name = errorLabels().value(code);
        if (name.isEmpty()) {
            bool ok = false;
            const int numeric = code.toInt(&ok);
            name = !ok ? QStringLiteral("Неизвестная ошибка")
                       : veyonErrorLabels().value(numeric, QStringLiteral("Неизвестная ошибка (%1)").arg(numeric));
        }
        rows.append({name, fmtNumber(object.value(code))});
    }
    return rows;
}

QList<QPair<QString, QString>> thumbnailMetricRows(const QJsonObject &values)
{
    // Только разрешённые агрегаты с локализованными единицами.
    static const QList<QPair<QString, QString>> counts = {
        {QStringLiteral("sessions"), QStringLiteral("Сеансы")},
        {QStringLiteral("max_sessions"), QStringLiteral("Лимит сеансов")},
        {QStringLiteral("active_captures"), QStringLiteral("Текущие захваты")},
        {QStringLiteral("captures"), QStringLiteral("Подготовлено изображений (всего)")},
        {QStringLiteral("total_captures"), QStringLiteral("Попытки захвата")},
        {QStringLiteral("cache_hits"), QStringLiteral("Выдано из кэша (всего)")},
        {QStringLiteral("connections"), QStringLiteral("Подключения (всего)")},
        {QStringLiteral("reconnects"), QStringLiteral("Переподключения")},
        {QStringLiteral("server_scaled_sessions"), QStringLiteral("Сеансы с уменьшением кадра на сервере")},
        {QStringLiteral("scale_requests"), QStringLiteral("Запросы размера кадра у сервера (всего)")},
        {QStringLiteral("busy"), QStringLiteral("Запросы без свободных ресурсов (всего)")},
        {QStringLiteral("evictions"), QStringLiteral("Удаления из кэша / сеансов (всего)")},
        {QStringLiteral("auth_failed"), QStringLiteral("Ошибки аутентификации")},
        {QStringLiteral("auth_failures"), QStringLiteral("Ошибки аутентификации")},
        {QStringLiteral("timeout"), QStringLiteral("Таймауты")},
        {QStringLiteral("timeouts"), QStringLiteral("Таймауты")},
        {QStringLiteral("protocol_error"), QStringLiteral("Ошибки протокола")},
        {QStringLiteral("protocol_errors"), QStringLiteral("Ошибки протокола")},
        {QStringLiteral("black_frames"), QStringLiteral("Чёрные кадры")},
        {QStringLiteral("server_port_closed"), QStringLiteral("Пропуски: порт Veyon закрыт")},
        {QStringLiteral("idle_sweeps"), QStringLiteral("Очистки неактивных соединений")},
        {QStringLiteral("cache_entries"), QStringLiteral("Записей в общем кэше")},
        {QStringLiteral("cache_entries_limit"), QStringLiteral("Лимит записей кэша")},
        {QStringLiteral("max_session_records"), QStringLiteral("Лимит записей реестра сеансов")},
        {QStringLiteral("max_image_variants"), QStringLiteral("Лимит вариантов на сеанс")},
        {QStringLiteral("max_thumbnail_dimension"), QStringLiteral("Макс. сторона миниатюры (px)")},
    };
    static const QList<QPair<QString, QString>> sizes = {
        {QStringLiteral("framebuffer_bytes"), QStringLiteral("Экран: сырые пиксели RFB")},
        {QStringLiteral("encoded_cache_bytes"), QStringLiteral("Кэш VNC: готовые PNG/JPEG")},
        {QStringLiteral("memory_bytes"), QStringLiteral("Занято экранами и буферами сеансов")},
        {QStringLiteral("memory_reserved_bytes"), QStringLiteral("Учтено в бюджете памяти")},
        {QStringLiteral("max_memory_bytes"), QStringLiteral("Бюджет памяти подключений")},
        {QStringLiteral("cache_bytes"), QStringLiteral("Кэш готовых изображений (PNG/JPEG)")},
        {QStringLiteral("cache_bytes_limit"), QStringLiteral("Лимит кэша")},
        {QStringLiteral("bytes_received"), QStringLiteral("Сетевой трафик: получено (всего)")},
        {QStringLiteral("bytes_sent"), QStringLiteral("Сетевой трафик: отправлено (всего)")},
    };
    static const QList<QPair<QString, QString>> durations = {
        {QStringLiteral("capture_seconds"), QStringLiteral("Время захвата (суммарно)")},
        {QStringLiteral("last_capture_seconds"), QStringLiteral("Последний захват")},
        {QStringLiteral("encoding_seconds"), QStringLiteral("Время кодирования (суммарно)")},
        {QStringLiteral("encode_seconds"), QStringLiteral("Время кодирования (суммарно)")},
    };
    QList<QPair<QString, QString>> rows;
    for (const auto &[key, label] : counts) {
        if (values.contains(key))
            rows.append({label, fmtNumber(values.value(key))});
    }
    for (const auto &[key, label] : sizes) {
        if (values.contains(key))
            rows.append({label, fmtBytes(values.value(key))});
    }
    for (const auto &[key, label] : durations) {
        if (values.contains(key))
            rows.append({label, fmtDuration(values.value(key))});
    }
    if (values.contains(QStringLiteral("max_screen_pixels")))
        rows.append({QStringLiteral("Лимит площади экрана"), fmtMegapixels(values.value(QStringLiteral("max_screen_pixels")))});
    if (values.contains(QStringLiteral("memory_peak_bytes")) && !values.value(QStringLiteral("memory_peak_bytes")).isNull())
        rows.append({QStringLiteral("Пик резервирования (backend, не RSS)"), fmtBytes(values.value(QStringLiteral("memory_peak_bytes")))});
    const QJsonValue errors = values.value(QStringLiteral("errors"));
    if (!errors.isUndefined() && !errors.isNull() && !errors.isObject())
        rows.append({QStringLiteral("Ошибки всего"), fmtNumber(errors)});
    rows << errorRows(errors) << errorRows(values.value(QStringLiteral("errors_by_code")));
    return rows;
}

QJsonObject without(QJsonObject object, const QStringList &keys)
{
    for (const QString &key : keys)
        object.remove(key);
    return object;
}

// Левая граница панели подробностей: перетаскивание меняет её ширину.
class DrawerResizeHandle : public QWidget
{
public:
    DrawerResizeHandle(QWidget *parent, std::function<void(int)> dragged) : QWidget(parent), m_dragged(std::move(dragged))
    {
        setCursor(Qt::SizeHorCursor);
        setToolTip(QStringLiteral("Перетащите, чтобы изменить ширину панели"));
    }

protected:
    void mousePressEvent(QMouseEvent *event) override
    {
        if (event->button() == Qt::LeftButton) {
            m_lastX = qRound(event->globalPosition().x());
            event->accept();
            return;
        }
        QWidget::mousePressEvent(event);
    }
    void mouseMoveEvent(QMouseEvent *event) override
    {
        if (m_lastX) {
            const int x = qRound(event->globalPosition().x());
            m_dragged(*m_lastX - x);
            m_lastX = x;
            event->accept();
            return;
        }
        QWidget::mouseMoveEvent(event);
    }
    void mouseReleaseEvent(QMouseEvent *event) override
    {
        if (event->button() == Qt::LeftButton) {
            m_lastX.reset();
            event->accept();
            return;
        }
        QWidget::mouseReleaseEvent(event);
    }

private:
    std::function<void(int)> m_dragged;
    std::optional<int> m_lastX;
};

// Полоса с числовой загрузкой в строке списка пулов.
class PoolLoadDelegate : public QStyledItemDelegate
{
public:
    using QStyledItemDelegate::QStyledItemDelegate;

    void paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const override
    {
        const QVariant values = index.data(LoadRole);
        if (!values.isValid()) {
            QStyledItemDelegate::paint(painter, option, index);
            return;
        }
        const QPoint load = values.toPoint();  // x - занято, y - лимит
        QStyleOptionProgressBar progress;
        progress.rect = option.rect.adjusted(8, 5, -8, -5);
        progress.palette = option.palette;
        progress.minimum = 0;
        progress.maximum = std::max(1, load.y());
        progress.progress = load.x();
        progress.text = index.data(Qt::DisplayRole).toString();
        progress.textVisible = true;
        progress.textAlignment = Qt::AlignCenter;
        QStyle *style = option.widget ? option.widget->style() : QApplication::style();
        style->drawControl(QStyle::CE_ProgressBar, &progress, painter);
    }
};

} // namespace

// --- Плитка ресурса ----------------------------------------------------------------------

ResourceTile::ResourceTile(const QString &key, const QString &title, QWidget *parent) : QFrame(parent), m_key(key)
{
    setObjectName(QStringLiteral("resourceTile"));
    setFocusPolicy(Qt::StrongFocus);
    setCursor(Qt::PointingHandCursor);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    setFixedHeight(116);
    setStyleSheet(QStringLiteral(
        "QFrame#resourceTile { background: palette(base); border: 1px solid palette(mid); border-radius: 7px; }"
        "QFrame#resourceTile:hover, QFrame#resourceTile:focus { border: 1px solid palette(highlight); }"
        "QFrame#resourceTile[selected=true] { border: 2px solid palette(highlight); }"
        "QLabel { border: none; background: transparent; }"));
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(12, 6, 12, 6);
    layout->setSpacing(1);
    auto *heading = new QHBoxLayout;
    m_title = new QLabel(title, this);
    QFont font = m_title->font();
    font.setBold(true);
    m_title->setFont(font);
    heading->addWidget(m_title);
    heading->addStretch();
    m_status = new QLabel(this);
    m_status->setFixedSize(7, 7);
    heading->addWidget(m_status);
    layout->addLayout(heading);
    m_value = new QLabel(NoData, this);
    QFont valueFont = m_value->font();
    valueFont.setPointSizeF(valueFont.pointSizeF() + 4);
    valueFont.setBold(true);
    m_value->setFont(valueFont);
    layout->addWidget(m_value);
    m_limit = new QLabel(this);
    layout->addWidget(m_limit);
    m_bar = new QProgressBar(this);
    m_bar->setRange(0, 1000);
    m_bar->setTextVisible(false);
    m_bar->setFixedHeight(4);
    layout->addWidget(m_bar);
    m_secondary = new QLabel(this);
    layout->addWidget(m_secondary);
    for (QWidget *child : findChildren<QWidget *>())
        child->setAttribute(Qt::WA_TransparentForMouseEvents);
    for (QLabel *label : {m_value, m_limit, m_secondary})
        label->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
}

QString ResourceTile::valueText() const
{
    return m_value->text();
}

void ResourceTile::updateUsage(const QString &value, const QString &limit, const QString &secondary,
                               std::optional<double> ratio, const QString &state, bool warning, bool selected)
{
    m_primary = {value, limit};
    m_value->setText(m_compact ? QStringLiteral("%1 / %2").arg(value, limit) : value);
    m_limit->setText(QStringLiteral("из ") + limit);
    m_secondary->setText(secondary);
    QString color = warning ? QStringLiteral("#d84b4b") : (ratio && *ratio >= 0.8 ? QStringLiteral("#d18c28") : QStringLiteral("#389d8c"));
    if (!ratio && !warning)
        color = QStringLiteral("palette(mid)");
    m_status->setStyleSheet(QStringLiteral("background: %1; border-radius: 3px;").arg(color));
    m_bar->setValue(qRound(std::min(1.0, ratio.value_or(0)) * 1000));
    const QString barStyle = QStringLiteral("QProgressBar { border: none; border-radius: 2px; background: palette(alternate-base); }"
                                         "QProgressBar::chunk { background: %1; border-radius: 2px; }")
                              .arg(color);
    if (m_bar->styleSheet() != barStyle)
        m_bar->setStyleSheet(barStyle);
    setToolTip(QStringLiteral("%1: %2 / %3\n%4\n%5").arg(m_title->text(), value, limit, secondary, state));
    setAccessibleName(toolTip());
    if (property("selected").toBool() != selected) {
        setProperty("selected", selected);
        style()->unpolish(this);
        style()->polish(this);
    }
}

void ResourceTile::setCompact(bool compact)
{
    // В узком окне значение и лимит в одной строке: место отдаётся пулам.
    m_compact = compact;
    setFixedHeight(compact ? 82 : 116);
    m_limit->setVisible(!compact);
    m_value->setText(compact ? QStringLiteral("%1 / %2").arg(m_primary.first, m_primary.second) : m_primary.first);
}

void ResourceTile::mousePressEvent(QMouseEvent *event)
{
    if (event->button() == Qt::LeftButton)
        emit activated(m_key);
    QFrame::mousePressEvent(event);
}

void ResourceTile::keyPressEvent(QKeyEvent *event)
{
    if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter || event->key() == Qt::Key_Space) {
        emit activated(m_key);
        event->accept();
        return;
    }
    QFrame::keyPressEvent(event);
}

// --- Окно ----------------------------------------------------------------------------------

ResourceMonitorDialog::ResourceMonitorDialog(CoreConnection *connection, QWidget *parent)
    : QWidget(parent), m_connection(connection)
{
    setWindowTitle(QStringLiteral("Мониторинг ресурсов"));
    resize(820, 620);
    setMinimumSize(640, 420);
    setWindowFlag(Qt::Window, true);
    setupUi();
    m_timer = new QTimer(this);
    connect(m_timer, &QTimer::timeout, this, &ResourceMonitorDialog::refresh);
    m_timer->start(RefreshIntervalMs);
    QTimer::singleShot(0, this, &ResourceMonitorDialog::refresh);
}

QTableWidget *ResourceMonitorDialog::makeTable(const QStringList &headers)
{
    auto *table = new QTableWidget(0, int(headers.size()), this);
    table->setHorizontalHeaderLabels(headers);
    table->verticalHeader()->hide();
    table->verticalHeader()->setDefaultSectionSize(26);
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setSelectionMode(QAbstractItemView::SingleSelection);
    table->setWordWrap(false);
    table->setTextElideMode(Qt::ElideRight);
    table->horizontalHeader()->setMinimumSectionSize(55);
    table->horizontalHeader()->setStretchLastSection(true);
    table->setMinimumHeight(70);
    return table;
}

void ResourceMonitorDialog::setupUi()
{
    setObjectName(QStringLiteral("resourceMonitor"));
    setStyleSheet(QStringLiteral(
        "QWidget#resourceMonitor QTableWidget { border: none; background: palette(base); }"
        "QWidget#resourceMonitor QHeaderView::section { background: palette(window); border: none; padding: 5px 8px; color: palette(text); }"
        "QWidget#resourceMonitor QTableWidget::item { padding: 4px 8px; border-bottom: 1px solid palette(alternate-base); }"
        "QFrame#monitorDrawer { background: palette(window); border: 1px solid palette(mid); border-radius: 8px; }"));
    m_stack = new QStackedLayout(this);
    m_stack->setContentsMargins(0, 0, 0, 0);
    m_stack->setStackingMode(QStackedLayout::StackAll);
    auto *dashboard = new QWidget(this);
    auto *outer = new QVBoxLayout(dashboard);
    outer->setContentsMargins(14, 12, 14, 12);
    outer->setSpacing(8);
    auto *heading = new QHBoxLayout;
    auto *title = new QLabel(QStringLiteral("Ресурсы"), this);
    QFont titleFont = title->font();
    titleFont.setPointSizeF(titleFont.pointSizeF() + 3);
    titleFont.setBold(true);
    title->setFont(titleFont);
    heading->addWidget(title);
    heading->addStretch();
    auto *cadence = new QLabel(QStringLiteral("Обновление 1 с"), this);
    cadence->setToolTip(QStringLiteral("Диагностика процесса Veyon обновляется раз в 5 секунд."));
    heading->addWidget(cadence);
    outer->addLayout(heading);
    m_tilesLayout = new QGridLayout;
    m_tilesLayout->setSpacing(8);
    for (const auto &[key, text] : QList<QPair<QString, QString>>{{QStringLiteral("cache"), QStringLiteral("Общий кэш")},
                                                                  {QStringLiteral("registry"), QStringLiteral("Реестр сеансов")},
                                                                  {QStringLiteral("vnc"), QStringLiteral("VNC")},
                                                                  {QStringLiteral("veyon"), QStringLiteral("Veyon WebAPI")}}) {
        auto *tile = new ResourceTile(key, text, dashboard);
        connect(tile, &ResourceTile::activated, this, &ResourceMonitorDialog::selectResource);
        m_tiles.insert(key, tile);
        m_tileKeys.append(key);
    }
    outer->addLayout(m_tilesLayout);
    m_warningBanner = new QLabel(this);
    m_warningBanner->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    m_warningBanner->setFixedHeight(fontMetrics().height() + 4);
    outer->addWidget(m_warningBanner);
    auto *poolHeading = new QHBoxLayout;
    auto *poolLabel = new QLabel(QStringLiteral("Пулы и задачи"), this);
    QFont poolFont = poolLabel->font();
    poolFont.setBold(true);
    poolLabel->setFont(poolFont);
    poolHeading->addWidget(poolLabel);
    poolHeading->addStretch();
    m_poolSummary = new QLabel(this);
    poolHeading->addWidget(m_poolSummary);
    outer->addLayout(poolHeading);
    m_poolTable = makeTable({QStringLiteral("Пул"), QStringLiteral("Занято / лимит"), QStringLiteral("Очередь")});
    m_poolTable->setItemDelegateForColumn(1, new PoolLoadDelegate(m_poolTable));
    m_poolTable->setColumnWidth(0, 350);
    m_poolTable->setColumnWidth(1, 140);
    m_poolTable->setShowGrid(false);
    m_poolTable->verticalHeader()->setDefaultSectionSize(30);
    outer->addWidget(m_poolTable, 1);
    m_stack->addWidget(dashboard);

    m_drawerLayer = new QWidget(this);
    m_drawerLayer->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Ignored);
    m_drawerLayer->setStyleSheet(QStringLiteral("QWidget#drawerShade { background: rgba(0, 0, 0, 65); }"));
    m_drawerLayer->setObjectName(QStringLiteral("drawerShade"));
    auto *drawerLayout = new QHBoxLayout(m_drawerLayer);
    drawerLayout->setSizeConstraint(QLayout::SetNoConstraint);
    drawerLayout->setContentsMargins(10, 10, 10, 10);
    drawerLayout->addStretch();
    m_detailsBody = new QFrame(m_drawerLayer);
    m_detailsBody->setObjectName(QStringLiteral("monitorDrawer"));
    m_detailsBody->setFixedWidth(m_drawerWidth);
    m_drawerHandle = new DrawerResizeHandle(m_detailsBody, [this](int delta) { resizeDrawer(delta); });
    m_detailsBody->installEventFilter(this);
    drawerLayout->addWidget(m_detailsBody);
    auto *details = new QVBoxLayout(m_detailsBody);
    details->setContentsMargins(18, 12, 14, 12);
    details->setSpacing(10);
    auto *drawerHeading = new QHBoxLayout;
    m_detailsTitle = new QLabel(QStringLiteral("Подробности"), this);
    m_detailsTitle->setWordWrap(true);
    QFont detailsFont = m_detailsTitle->font();
    detailsFont.setPointSizeF(detailsFont.pointSizeF() + 2);
    detailsFont.setBold(true);
    m_detailsTitle->setFont(detailsFont);
    drawerHeading->addWidget(m_detailsTitle, 1);
    m_drawerExpand = new QToolButton(m_detailsBody);
    m_drawerExpand->setToolButtonStyle(Qt::ToolButtonIconOnly);
    updateDrawerExpandButton();
    connect(m_drawerExpand, &QToolButton::clicked, this, &ResourceMonitorDialog::toggleDrawerExpanded);
    drawerHeading->addWidget(m_drawerExpand);
    m_drawerClose = new QToolButton(m_detailsBody);
    m_drawerClose->setToolButtonStyle(Qt::ToolButtonIconOnly);
    m_drawerClose->setIcon(style()->standardIcon(QStyle::SP_TitleBarCloseButton));
    m_drawerClose->setToolTip(QStringLiteral("Закрыть подробности"));
    m_drawerClose->setAccessibleName(QStringLiteral("Закрыть подробности"));
    connect(m_drawerClose, &QToolButton::clicked, this, &ResourceMonitorDialog::closeDrawer);
    drawerHeading->addWidget(m_drawerClose);
    details->addLayout(drawerHeading);
    m_detailsScope = new QLabel(this);
    m_detailsScope->setWordWrap(true);
    details->addWidget(m_detailsScope);
    m_poolDetails = new QWidget(m_detailsBody);
    auto *summary = new QVBoxLayout(m_poolDetails);
    summary->setContentsMargins(0, 0, 0, 0);
    summary->setSpacing(6);
    m_poolLoad = new QLabel(m_poolDetails);
    summary->addWidget(m_poolLoad);
    m_poolLoadBar = new QProgressBar(m_poolDetails);
    m_poolLoadBar->setFixedHeight(8);
    m_poolLoadBar->setTextVisible(false);
    summary->addWidget(m_poolLoadBar);
    m_poolQueue = new QLabel(m_poolDetails);
    summary->addWidget(m_poolQueue);
    m_poolSources = makeTable({QStringLiteral("Источник"), QStringLiteral("Выполняется"), QStringLiteral("В очереди")});
    m_poolSources->setShowGrid(false);
    m_poolSources->setSelectionMode(QAbstractItemView::NoSelection);
    m_poolSources->setFocusPolicy(Qt::NoFocus);
    m_poolSources->horizontalHeader()->setStretchLastSection(false);
    m_poolSources->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    m_poolSources->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    m_poolSources->horizontalHeader()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    summary->addWidget(m_poolSources);
    details->addWidget(m_poolDetails);
    m_detailTabs = new QTabWidget(this);
    m_detailMetrics = makeTable({QStringLiteral("Показатель"), QStringLiteral("Значение")});
    m_detailMetrics->setShowGrid(false);
    m_detailMetrics->setWordWrap(true);
    m_detailMetrics->setColumnWidth(0, 265);
    m_tasks = makeTable({QStringLiteral("Действие"), QStringLiteral("Хост / нода"), QStringLiteral("Источник"),
                         QStringLiteral("Состояние"), QStringLiteral("Время")});
    m_tasks->horizontalHeaderItem(4)->setToolTip(QStringLiteral("Длительность выполнения или ожидания в очереди"));
    m_tasks->setShowGrid(false);
    m_tasks->horizontalHeader()->setStretchLastSection(false);
    m_tasks->horizontalHeader()->setSectionResizeMode(QHeaderView::Interactive);
    const QList<int> widths = {150, 170, 105, 125, 90};
    for (int column = 0; column < widths.size(); ++column)
        m_tasks->setColumnWidth(column, widths.at(column));
    // Действию отдаётся свободная ширина, ручные размеры остальных столбцов сохраняются.
    connect(m_tasks->horizontalHeader(), &QHeaderView::sectionResized, this, [this](int index, int, int width) {
        if (m_adjustingTaskWidth || !m_tasks->isVisible())
            return;
        if (index == 0)
            m_taskWidth = width;
        fitTaskWidth();
    });
    m_tasks->viewport()->installEventFilter(this);
    m_tasksPage = new QWidget(this);
    auto *tasksLayout = new QVBoxLayout(m_tasksPage);
    tasksLayout->setContentsMargins(0, 0, 0, 0);
    m_tasksEmpty = new QLabel(QStringLiteral("Нет выполняющихся и ожидающих заданий"), m_tasksPage);
    m_tasksEmpty->setAlignment(Qt::AlignCenter);
    m_tasksEmpty->setWordWrap(true);
    tasksLayout->addWidget(m_tasksEmpty, 1);
    tasksLayout->addWidget(m_tasks, 1);
    m_detailTabs->addTab(m_tasksPage, QStringLiteral("Задачи"));
    m_detailTabs->addTab(m_detailMetrics, QStringLiteral("Показатели"));
    details->addWidget(m_detailTabs, 1);
    m_veyonRestart = new QPushButton(QStringLiteral("Перезапустить сервис Veyon"), this);
    connect(m_veyonRestart, &QPushButton::clicked, this, &ResourceMonitorDialog::restartVeyon);
    details->addWidget(m_veyonRestart);
    m_stack->addWidget(m_drawerLayer);
    m_drawerLayer->hide();
    m_sizeGrip = new QSizeGrip(this);
    m_sizeGrip->setToolTip(QStringLiteral("Изменить размер окна"));
    m_sizeGrip->setAccessibleName(QStringLiteral("Изменить размер окна"));
    positionSizeGrip();
    connect(m_poolTable, &QTableWidget::itemSelectionChanged, this, [this] {
        const QList<QTableWidgetItem *> items = m_poolTable->selectedItems();
        if (!items.isEmpty())
            selectPool(m_poolTable->item(items.first()->row(), 0)->data(Qt::UserRole).toString());
    });
    connect(m_poolTable, &QTableWidget::itemClicked, this, [this](QTableWidgetItem *item) {
        if (m_drawerLayer->isHidden())
            selectPool(m_poolTable->item(item->row(), 0)->data(Qt::UserRole).toString());
    });
    arrangeTiles();
}

void ResourceMonitorDialog::fitTaskWidth()
{
    m_adjustingTaskWidth = true;
    int others = 0;
    for (int column = 1; column < 5; ++column)
        others += m_tasks->columnWidth(column);
    m_tasks->setColumnWidth(0, std::max(m_taskWidth, m_tasks->viewport()->width() - others));
    m_adjustingTaskWidth = false;
}

void ResourceMonitorDialog::arrangeTiles()
{
    QStringList visible;
    for (const QString &key : std::as_const(m_tileKeys)) {
        if (m_resources.contains(key))
            visible.append(key);
    }
    const int columns = width() >= 780 ? 4 : 2;
    const QStringList order = visible + QStringList{QString::number(columns)};
    if (order == m_tileOrder)
        return;
    m_tileOrder = order;
    for (const QString &key : std::as_const(m_tileKeys)) {
        ResourceTile *tile = m_tiles.value(key);
        m_tilesLayout->removeWidget(tile);
        tile->setVisible(visible.contains(key));
        tile->setCompact(columns == 2);
    }
    for (int column = 0; column < 4; ++column)
        m_tilesLayout->setColumnStretch(column, column < columns ? 1 : 0);
    for (int index = 0; index < visible.size(); ++index)
        m_tilesLayout->addWidget(m_tiles.value(visible.at(index)), index / columns, index % columns);
}

void ResourceMonitorDialog::resizeEvent(QResizeEvent *event)
{
    QWidget::resizeEvent(event);
    arrangeTiles();
    applyDrawerWidth();
    positionSizeGrip();
}

void ResourceMonitorDialog::positionSizeGrip()
{
    m_sizeGrip->adjustSize();
    m_sizeGrip->move(width() - m_sizeGrip->width(), height() - m_sizeGrip->height());
    m_sizeGrip->raise();
}

bool ResourceMonitorDialog::eventFilter(QObject *watched, QEvent *event)
{
    if (watched == m_detailsBody && event->type() == QEvent::Resize) {
        m_drawerHandle->setGeometry(0, 0, 7, m_detailsBody->height());
        m_drawerHandle->raise();
    } else if (m_tasks && watched == m_tasks->viewport() && event->type() == QEvent::Resize) {
        fitTaskWidth();
    }
    return QWidget::eventFilter(watched, event);
}

void ResourceMonitorDialog::applyDrawerWidth()
{
    const QMargins margins = m_drawerLayer->layout()->contentsMargins();
    const int available = std::max(0, width() - margins.left() - margins.right());
    m_detailsBody->setFixedWidth(m_drawerExpanded ? available : std::min(m_drawerWidth, available));
}

void ResourceMonitorDialog::resizeDrawer(int delta)
{
    if (!delta)
        return;
    const QMargins margins = m_drawerLayer->layout()->contentsMargins();
    const int available = std::max(0, width() - margins.left() - margins.right());
    m_drawerWidth = std::min(available, std::max(360, m_detailsBody->width() + delta));
    m_drawerExpanded = false;
    updateDrawerExpandButton();
    applyDrawerWidth();
}

void ResourceMonitorDialog::toggleDrawerExpanded()
{
    m_drawerExpanded = !m_drawerExpanded;
    updateDrawerExpandButton();
    applyDrawerWidth();
}

void ResourceMonitorDialog::updateDrawerExpandButton()
{
    const QString text = m_drawerExpanded ? QStringLiteral("Свернуть подробности") : QStringLiteral("Развернуть подробности");
    m_drawerExpand->setIcon(style()->standardIcon(m_drawerExpanded ? QStyle::SP_TitleBarNormalButton : QStyle::SP_TitleBarMaxButton));
    m_drawerExpand->setToolTip(text);
    m_drawerExpand->setAccessibleName(text);
}

bool ResourceMonitorDialog::isDrawerOpen() const
{
    return !m_drawerLayer->isHidden();
}

void ResourceMonitorDialog::openDrawer()
{
    applyDrawerWidth();
    m_drawerLayer->show();
    m_stack->setCurrentWidget(m_drawerLayer);
    m_sizeGrip->raise();
    renderDetails();
    m_detailTabs->setCurrentWidget(m_selected && m_selected->first == QLatin1String("pool") ? m_tasksPage
                                                                                              : static_cast<QWidget *>(m_detailMetrics));
    m_drawerClose->setFocus();
}

void ResourceMonitorDialog::closeDrawer()
{
    m_drawerLayer->hide();
    if (m_selected && m_selected->first == QLatin1String("resource") && m_tiles.contains(m_selected->second))
        m_tiles.value(m_selected->second)->setFocus();
    else
        m_poolTable->setFocus();
}

void ResourceMonitorDialog::keyPressEvent(QKeyEvent *event)
{
    if (event->key() == Qt::Key_Escape && isDrawerOpen()) {
        closeDrawer();
        event->accept();
        return;
    }
    QWidget::keyPressEvent(event);
}

void ResourceMonitorDialog::selectResource(const QString &key)
{
    m_selected = QPair<QString, QString>{QStringLiteral("resource"), key};
    m_detailTabs->setCurrentWidget(m_detailMetrics);
    {
        const QSignalBlocker blocker(m_poolTable);
        m_poolTable->clearSelection();
    }
    renderResources();
    openDrawer();
}

void ResourceMonitorDialog::selectPool(const QString &key)
{
    if (key.isEmpty() || key.startsWith(QLatin1String("group:")))
        return;
    m_selected = QPair<QString, QString>{QStringLiteral("pool"), key};
    m_detailTabs->setCurrentWidget(m_tasksPage);
    renderResources();
    openDrawer();
}

void ResourceMonitorDialog::syncTable(QTableWidget *table, const QList<Row> &rows)
{
    // Ячейки обновляются на месте: выделение, ширины и прокрутка сохраняются.
    const int scroll = table->verticalScrollBar()->value();
    const int horizontal = table->horizontalScrollBar()->value();
    const QList<QTableWidgetItem *> selected = table->selectedItems();
    QString selectedKey = selected.isEmpty() ? QString() : selected.first()->data(Qt::UserRole).toString();
    {
        const QSignalBlocker blocker(table);
        table->setRowCount(int(rows.size()));
        for (int row = 0; row < rows.size(); ++row) {
            const Row &entry = rows.at(row);
            for (int column = 0; column < entry.values.size(); ++column) {
                QTableWidgetItem *item = table->item(row, column);
                if (!item) {
                    item = new QTableWidgetItem;
                    table->setItem(row, column, item);
                }
                if (item->text() != entry.values.at(column)) {
                    item->setText(entry.values.at(column));
                    item->setToolTip(entry.values.at(column));
                }
                item->setData(Qt::UserRole, entry.key);
                item->setForeground(entry.warning ? QBrush(QColor(QStringLiteral("#e53935"))) : QBrush());
            }
        }
        // Выделение пула определяется ключом, а не позицией строки.
        if (table == m_poolTable)
            selectedKey = m_selected && m_selected->first == QLatin1String("pool") ? m_selected->second : QString();
        table->clearSelection();
        if (!selectedKey.isEmpty()) {
            for (int row = 0; row < rows.size(); ++row) {
                if (rows.at(row).key == selectedKey) {
                    table->setCurrentCell(row, 0);
                    table->selectRow(row);
                    break;
                }
            }
        }
    }
    table->verticalScrollBar()->setValue(scroll);
    table->horizontalScrollBar()->setValue(horizontal);
}

void ResourceMonitorDialog::refresh()
{
    if (m_inFlight)
        return;
    m_inFlight = true;
    m_connection->get(QStringLiteral("/monitor"), this, [this](const ApiResult &result) {
        m_inFlight = false;
        if (!result.ok)
            return;
        applySnapshot(result.object());
    });
}

void ResourceMonitorDialog::applySnapshot(const QJsonObject &snapshot)
{
    m_snapshot = snapshot;
    renderPools();
    renderResources();
    renderDetails();
    if (!m_loaded) {
        m_loaded = true;
        emit loaded();
    }
}

void ResourceMonitorDialog::renderPools()
{
    m_pools.clear();
    QList<Row> rows;
    QList<QPair<QString, QJsonObject>> ordered;
    for (const QJsonValue &value : m_snapshot.value(QStringLiteral("pools")).toArray()) {
        const QJsonObject pool = value.toObject();
        const QString key = pool.value(QStringLiteral("key")).toString();
        const QJsonObject stats = pool.value(QStringLiteral("stats")).toObject();
        m_pools.insert(key, pool);
        rows.append({key, {pool.value(QStringLiteral("title")).toString(), fmtLoad(stats), fmtNumber(stats.value(QStringLiteral("pending")))}});
        ordered.append({key, stats});
    }
    m_poolSummary->setText(QStringLiteral("%1 пулов, потоков ОС: %2")
                               .arg(m_pools.size())
                               .arg(m_snapshot.value(QStringLiteral("threads")).toInt()));
    m_poolSummary->setToolTip(m_snapshot.value(QStringLiteral("thread_breakdown")).toString());
    syncTable(m_poolTable, rows);
    for (int row = 0; row < ordered.size(); ++row) {
        const QJsonObject &stats = ordered.at(row).second;
        m_poolTable->item(row, 1)->setData(LoadRole, QPoint(stats.value(QStringLiteral("active")).toInt(),
                                                            stats.value(QStringLiteral("max_workers")).toInt()));
        for (int column : {1, 2})
            m_poolTable->item(row, column)->setTextAlignment(Qt::AlignCenter);
    }
}

namespace {

QPair<QString, bool> budgetState(const QJsonObject &values)
{
    QStringList warnings;
    if (values.value(QStringLiteral("over_budget")).toBool())
        warnings.append(QStringLiteral("Превышен бюджет"));
    if (values.value(QStringLiteral("sessions_over_limit")).toBool())
        warnings.append(QStringLiteral("Превышен лимит сеансов"));
    if (values.value(QStringLiteral("allocations_blocked")).toBool())
        warnings.append(QStringLiteral("Новые выделения заблокированы"));
    if (!warnings.isEmpty())
        return {warnings.join(QStringLiteral(" · ")), true};
    return {values.isEmpty() ? NoData : QStringLiteral("В пределах лимитов"), false};
}

} // namespace

void ResourceMonitorDialog::renderResources()
{
    const QJsonObject m = m_snapshot.value(QStringLiteral("thumbnails")).toObject();
    const QStringList sources = [this] {
        QStringList list;
        for (const QJsonValue &value : m_snapshot.value(QStringLiteral("thumbnail_sources")).toArray())
            list.append(value.toString());
        return list;
    }();
    m_resources.clear();
    QList<Row> rows;
    auto add = [&](const QString &key, const QString &title, const QString &usage, const QString &state, bool warning,
                   const QList<QPair<QString, QString>> &details, const QString &scope) {
        m_resources.insert(key, {title, details, scope});
        rows.append({key, {title, usage, state}, warning});
    };
    QList<QPair<QString, QString>> common;
    for (const auto &[key, label] : QList<QPair<QString, QString>>{{QStringLiteral("captures"), QStringLiteral("Успешные ответы источников")},
                                                                   {QStringLiteral("cache_hits"), QStringLiteral("Ответы из общего кэша")},
                                                                   {QStringLiteral("evictions"), QStringLiteral("Удалено из общего кэша")}})
        common.append({label, fmtNumber(m.value(key))});
    for (const auto &[label, value] : errorRows(m.value(QStringLiteral("errors"))))
        common.append({QStringLiteral("Ошибки всех источников: ") + label, value});
    add(QStringLiteral("cache"), QStringLiteral("Общий кэш"),
        QStringLiteral("%1 / %2 · %3 / %4 записей")
            .arg(fmtBytes(m.value(QStringLiteral("cache_bytes"))), fmtBytes(m.value(QStringLiteral("cache_bytes_limit"))),
                 fmtNumber(m.value(QStringLiteral("cache_entries"))), fmtNumber(m.value(QStringLiteral("cache_entries_limit")))),
        m.isEmpty() ? NoData : QStringLiteral("В пределах лимитов"), false, common,
        QStringLiteral("Счётчики фасада миниатюр, с запуска ядра"));
    auto [registryState, registryWarning] = budgetState(m);
    QList<QPair<QString, QString>> registryDetails;
    for (const auto &[key, label] : QList<QPair<QString, QString>>{{QStringLiteral("subscriptions"), QStringLiteral("Подписки")},
                                                                   {QStringLiteral("active_timers"), QStringLiteral("Таймеры миниатюр")},
                                                                   {QStringLiteral("captures_active"), QStringLiteral("Текущие захваты")}})
        registryDetails.append({label, fmtNumber(m.value(key))});
    add(QStringLiteral("registry"), QStringLiteral("Реестр сеансов"),
        QStringLiteral("%1 / %2").arg(fmtNumber(m.value(QStringLiteral("sessions"))), fmtNumber(m.value(QStringLiteral("max_session_records")))),
        registryState, registryWarning, registryDetails, QStringLiteral("Текущее состояние фасада миниатюр"));
    const QJsonObject backends = m.value(QStringLiteral("backends")).toObject();
    const QJsonObject vnc = backends.value(QStringLiteral("vnc")).toObject();
    if (sources.contains(QStringLiteral("vnc"))) {
        auto [state, warning] = budgetState(vnc);
        add(QStringLiteral("vnc"), QStringLiteral("VNC"),
            QStringLiteral("%1 / %2 сеансов · %3 / %4")
                .arg(fmtNumber(vnc.value(QStringLiteral("sessions"))), fmtNumber(vnc.value(QStringLiteral("max_sessions"))),
                     fmtBytes(vnc.value(QStringLiteral("memory_reserved_bytes"))), fmtBytes(vnc.value(QStringLiteral("max_memory_bytes")))),
            state, warning,
            thumbnailMetricRows(without(vnc, {QStringLiteral("sessions"), QStringLiteral("max_sessions"),
                                              QStringLiteral("memory_reserved_bytes"), QStringLiteral("max_memory_bytes")})),
            QStringLiteral("Счётчики backend VNC, с запуска ядра"));
    }
    const QJsonObject veyon = m_snapshot.value(QStringLiteral("veyon")).toObject();
    const QJsonObject veyonStats = veyon.value(QStringLiteral("stats")).toObject();
    if (veyon.value(QStringLiteral("relevant")).toBool()) {
        static const QHash<QString, QString> statuses = {
            {QStringLiteral("running"), QStringLiteral("Работает")},
            {QStringLiteral("stopped"), QStringLiteral("Остановлен")},
            {QStringLiteral("cli_missing"), QStringLiteral("CLI не найден")},
            {QStringLiteral("unknown"), NoData},
        };
        const QString status = statuses.value(veyon.value(QStringLiteral("status")).toString(), NoData);
        QList<QPair<QString, QString>> details = {
            {QStringLiteral("Выделено процессу"), fmtMemMb(veyonStats.value(QStringLiteral("commit_mb")))},
            {QStringLiteral("PID"), fmtNumber(veyonStats.value(QStringLiteral("pid")))},
            {QStringLiteral("Потоки процесса"), fmtNumber(veyonStats.value(QStringLiteral("threads")))},
            {QStringLiteral("TCP-подключения"), fmtNumber(veyonStats.value(QStringLiteral("webapi_established")))},
            {QStringLiteral("TCP: ожидают закрытия"), fmtNumber(veyonStats.value(QStringLiteral("webapi_close_wait")))},
        };
        details << thumbnailMetricRows(without(backends.value(QStringLiteral("veyon")).toObject(), {QStringLiteral("sessions")}));
        add(QStringLiteral("veyon"), QStringLiteral("Veyon WebAPI"),
            QStringLiteral("%1 / %2 подключений · RSS %3")
                .arg(fmtNumber(veyon.value(QStringLiteral("connections"))), fmtNumber(veyon.value(QStringLiteral("limit"))),
                     fmtMemMb(veyonStats.value(QStringLiteral("rss_mb")))),
            status, status == QStringLiteral("Остановлен") || status == QStringLiteral("CLI не найден"), details,
            QStringLiteral("Счётчики backend Veyon, с запуска ядра; процесс - сейчас"));
    }
    arrangeTiles();
    struct Usage {
        QJsonValue used;
        QJsonValue limit;
        bool bytes;
        QString secondary;
    };
    QHash<QString, Usage> usage = {
        {QStringLiteral("cache"),
         {m.value(QStringLiteral("cache_bytes")), m.value(QStringLiteral("cache_bytes_limit")), true,
          QStringLiteral("%1 / %2 записей").arg(fmtNumber(m.value(QStringLiteral("cache_entries"))), fmtNumber(m.value(QStringLiteral("cache_entries_limit"))))}},
        {QStringLiteral("registry"),
         {m.value(QStringLiteral("sessions")), m.value(QStringLiteral("max_session_records")), false, QStringLiteral("Общие записи источников")}},
        {QStringLiteral("vnc"),
         {vnc.value(QStringLiteral("memory_reserved_bytes")), vnc.value(QStringLiteral("max_memory_bytes")), true,
          QStringLiteral("%1 / %2 сеансов · с буферами").arg(fmtNumber(vnc.value(QStringLiteral("sessions"))), fmtNumber(vnc.value(QStringLiteral("max_sessions"))))}},
        {QStringLiteral("veyon"),
         {veyon.value(QStringLiteral("connections")), veyon.value(QStringLiteral("limit")), false,
          QStringLiteral("RSS %1").arg(fmtMemMb(veyonStats.value(QStringLiteral("rss_mb"))))}},
    };
    QStringList warnings;
    QStringList warningTitles;
    for (const Row &row : std::as_const(rows)) {
        const Usage entry = usage.value(row.key);
        const std::optional<double> numerator = number(entry.used);
        const std::optional<double> denominator = number(entry.limit);
        std::optional<double> ratio;
        if (numerator && denominator && *denominator)
            ratio = *numerator / *denominator;
        QString secondary = entry.secondary;
        if (row.key == QLatin1String("veyon"))
            secondary += QStringLiteral(" · ") + row.values.at(2);
        QString limitText = entry.bytes ? fmtBytes(entry.limit) : fmtNumber(entry.limit);
        if (row.key == QLatin1String("veyon") && !entry.limit.isUndefined() && !entry.limit.isNull())
            limitText += QStringLiteral(" подключений");
        else if (row.key == QLatin1String("registry") && !entry.limit.isUndefined() && !entry.limit.isNull())
            limitText += QStringLiteral(" записей");
        m_tiles.value(row.key)->updateUsage(entry.bytes ? fmtBytes(entry.used) : fmtNumber(entry.used), limitText, secondary,
                                            ratio, row.values.at(2), row.warning,
                                            m_selected && *m_selected == QPair<QString, QString>{QStringLiteral("resource"), row.key});
        if (row.warning) {
            warnings.append(row.values.at(0) + QStringLiteral(": ") + row.values.at(2));
            warningTitles.append(row.values.at(0));
        }
    }
    const bool blocked = m.value(QStringLiteral("allocations_blocked")).toBool() || vnc.value(QStringLiteral("allocations_blocked")).toBool();
    if (!warnings.isEmpty()) {
        m_warningBanner->setText(blocked ? QStringLiteral("Превышены лимиты · новые выделения заблокированы")
                                         : QStringLiteral("Требуют внимания: ") + warningTitles.join(QStringLiteral(", ")));
        m_warningBanner->setStyleSheet(QStringLiteral("color: #d84b4b;"));
        m_warningBanner->setToolTip(warnings.join(QLatin1Char('\n')));
    } else {
        m_warningBanner->setText(QStringLiteral("Выберите ресурс или пул, чтобы открыть диагностику"));
        m_warningBanner->setStyleSheet(QString());
        m_warningBanner->setToolTip(QStringLiteral(
            "Память VNC включает рабочие буферы. RSS - память процесса Veyon. КБ = 1024 Б, МБ = 1024 КБ."));
    }
}

void ResourceMonitorDialog::renderDetails()
{
    const bool isPool = m_selected && m_selected->first == QLatin1String("pool");
    const bool known = m_selected && (isPool ? m_pools.contains(m_selected->second) : m_resources.contains(m_selected->second));
    if (!known) {
        m_selected.reset();
        m_detailsTitle->setText(QStringLiteral("Выберите ресурс или пул"));
        syncTable(m_detailMetrics, {});
        syncTable(m_tasks, {});
        m_poolDetails->hide();
        m_detailTabs->setTabVisible(0, false);
        m_detailsScope->setText(QStringLiteral("Выбранный элемент больше не доступен"));
        m_veyonRestart->hide();
        return;
    }
    m_veyonRestart->setVisible(*m_selected == QPair<QString, QString>{QStringLiteral("resource"), QStringLiteral("veyon")});
    m_poolDetails->setVisible(isPool);
    m_detailTabs->setTabVisible(0, isPool);
    QList<QPair<QString, QString>> metrics;
    if (isPool) {
        const QJsonObject entry = m_pools.value(m_selected->second);
        const QJsonObject stats = entry.value(QStringLiteral("stats")).toObject();
        m_detailsTitle->setText(entry.value(QStringLiteral("title")).toString());
        m_detailsScope->setText(QStringLiteral("Общий пул · задания всех источников"));
        const int active = stats.value(QStringLiteral("active")).toInt();
        const int limit = stats.value(QStringLiteral("max_workers")).toInt();
        const int pending = stats.value(QStringLiteral("pending")).toInt();
        const QString unit = stats.value(QStringLiteral("limit_unit")).toString(QStringLiteral("потоков"));
        const int reserved = stats.value(QStringLiteral("interactive_reserved")).toInt();
        QString text = QStringLiteral("%1 из %2 %3").arg(active).arg(limit).arg(unit);
        if (reserved)
            text += QStringLiteral(", ещё %1 - только для кнопок").arg(reserved);
        m_poolLoad->setText(text);
        m_poolLoadBar->setRange(0, std::max(1, limit + reserved));
        m_poolLoadBar->setValue(active);
        m_poolQueue->setText(QStringLiteral("В очереди: %1").arg(pending));
        QStringList sourceOrder;
        QHash<QString, QPair<int, int>> counts;
        for (const QJsonValue &label : m_snapshot.value(QStringLiteral("source_labels")).toArray()) {
            sourceOrder.append(label.toString());
            counts.insert(label.toString(), {0, 0});
        }
        const QJsonArray tasks = entry.value(QStringLiteral("tasks")).toArray();
        for (const QJsonValue &value : tasks) {
            const QJsonObject task = value.toObject();
            const QString label = task.value(QStringLiteral("source")).toString();
            if (!counts.contains(label)) {
                sourceOrder.append(label);
                counts.insert(label, {0, 0});
            }
            if (task.value(QStringLiteral("state")).toString() != QLatin1String("running"))
                ++counts[label].second;
            else
                ++counts[label].first;
        }
        QList<Row> sourceRows;
        for (const QString &label : std::as_const(sourceOrder))
            sourceRows.append({label, {label, QString::number(counts.value(label).first), QString::number(counts.value(label).second)}});
        syncTable(m_poolSources, sourceRows);
        for (int row = 0; row < m_poolSources->rowCount(); ++row) {
            for (int column : {1, 2})
                m_poolSources->item(row, column)->setTextAlignment(Qt::AlignCenter);
        }
        int height = m_poolSources->horizontalHeader()->height() + 2 * m_poolSources->frameWidth();
        for (int row = 0; row < m_poolSources->rowCount(); ++row)
            height += m_poolSources->rowHeight(row);
        m_poolSources->setFixedHeight(height);
        for (const auto &[key, label] : QList<QPair<QString, QString>>{{QStringLiteral("submitted"), QStringLiteral("Поступило (за время работы пула)")},
                                                                       {QStringLiteral("completed"), QStringLiteral("Завершено")},
                                                                       {QStringLiteral("failed"), QStringLiteral("Ошибок")},
                                                                       {QStringLiteral("cancelled"), QStringLiteral("Отменено")}})
            metrics.append({label, fmtNumber(stats.value(key))});
        QList<Row> taskRows;
        for (int index = 0; index < tasks.size(); ++index) {
            const QJsonObject task = tasks.at(index).toObject();
            QString id = task.value(QStringLiteral("task_id")).toString();
            if (id.isEmpty())
                id = QString::number(index);
            taskRows.append({id,
                             {task.value(QStringLiteral("label")).toString(), task.value(QStringLiteral("target")).toString(),
                              task.value(QStringLiteral("source")).toString(),
                              task.value(QStringLiteral("state")).toString() == QLatin1String("pending") ? QStringLiteral("В очереди")
                                                                                                          : QStringLiteral("Выполняется"),
                              fmtDuration(task.value(QStringLiteral("duration")))}});
        }
        syncTable(m_tasks, taskRows);
        m_tasks->setVisible(!taskRows.isEmpty());
        m_tasksEmpty->setVisible(taskRows.isEmpty());
        const bool dark = palette().base().color().lightness() < 128;
        for (int row = 0; row < tasks.size(); ++row) {
            const bool running = tasks.at(row).toObject().value(QStringLiteral("state")).toString() == QLatin1String("running");
            QTableWidgetItem *item = m_tasks->item(row, 3);
            item->setForeground(QColor(running ? (dark ? QStringLiteral("#79c5ff") : QStringLiteral("#17639b"))
                                               : (dark ? QStringLiteral("#edc16a") : QStringLiteral("#885900"))));
            QFont font = item->font();
            font.setBold(running);
            item->setFont(font);
        }
    } else {
        const Resource resource = m_resources.value(m_selected->second);
        m_detailsTitle->setText(resource.title);
        m_detailsScope->setText(resource.scope);
        metrics = resource.details;
    }
    m_detailsTitle->setToolTip(m_detailsTitle->text());
    QList<Row> metricRows;
    for (int index = 0; index < metrics.size(); ++index)
        metricRows.append({QString::number(index), {metrics.at(index).first, metrics.at(index).second}});
    syncTable(m_detailMetrics, metricRows);
    m_detailMetrics->resizeRowsToContents();
}

void ResourceMonitorDialog::restartVeyon()
{
    // Перезапуск локальной службы Veyon (сброс памяти WebAPI); права запрашивает ядро.
    const QMessageBox::StandardButton answer = QMessageBox::question(
        this, QStringLiteral("Перезапуск сервиса Veyon"),
        QStringLiteral("Перезапустить сервис Veyon?\n\nМиниатюры и браузерные сеансы связи прервутся\n"
                       "и восстановятся автоматически через 5-10 секунд.\n\n"
                       "Может появиться системный запрос авторизации -\nподтвердите его для перезапуска."),
        QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
    if (answer != QMessageBox::Yes)
        return;
    m_veyonRestart->setEnabled(false);
    m_veyonRestart->setText(QStringLiteral("Перезапуск…"));
    m_connection->request("POST", QStringLiteral("/monitor/veyon-restart"), QJsonValue(), {}, this,
                          [this](const ApiResult &result) {
                              m_veyonRestart->setEnabled(true);
                              m_veyonRestart->setText(QStringLiteral("Перезапустить сервис Veyon"));
                              const bool ok = result.ok && result.object().value(QStringLiteral("ok")).toBool();
                              if (ok) {
                                  QMessageBox::information(this, QStringLiteral("Перезапуск сервиса Veyon"),
                                                           QStringLiteral("Сервис Veyon перезапущен. Память освобождена."));
                                  return;
                              }
                              const QString error = result.ok ? result.object().value(QStringLiteral("error")).toString() : result.message;
                              QMessageBox::warning(this, QStringLiteral("Перезапуск сервиса Veyon"),
                                                   QStringLiteral("Не удалось перезапустить сервис Veyon.")
                                                       + (error.isEmpty() ? QString() : QStringLiteral("\n\n") + error));
                          },
                          90'000);
}

void ResourceMonitorDialog::closeEvent(QCloseEvent *event)
{
    m_timer->stop();
    QWidget::closeEvent(event);
}

} // namespace dno
