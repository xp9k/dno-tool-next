#include "ui/tools/pingplot.h"
#include <QContextMenuEvent>
#include <QFontMetricsF>
#include <QGuiApplication>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QWheelEvent>

#include <algorithm>
#include <cmath>
#include <limits>

namespace dno {

namespace {

// Доля текста на оси, после которой следующий уровень подписей не выводится
// (число уже выведенных подписей, доля длины оси).
const QList<QPair<int, double>> kTextFillLimits = {{0, 0.8}, {2, 0.6}, {4, 0.4}, {6, 0.2}};
const double kGridAlpha = 0.2 * 255;

} // namespace

PingPlot::PingPlot(QWidget *parent) : QWidget(parent)
{
    setMouseTracking(false);
    setFocusPolicy(Qt::ClickFocus);
}

// --- Кривые ------------------------------------------------------------------------------

void PingPlot::setCurve(const QString &name, const QColor &color)
{
    for (Curve &curve : m_curves) {
        if (curve.name == name) {
            curve.color = color;
            update();
            return;
        }
    }
    m_curves.append({name, color, {}, {}});
    update();
}

void PingPlot::setCurveData(const QString &name, const std::deque<double> &x, const std::deque<double> &y)
{
    for (Curve &curve : m_curves) {
        if (curve.name == name) {
            curve.x.assign(x.begin(), x.end());
            curve.y.assign(y.begin(), y.end());
            update();
            return;
        }
    }
}

void PingPlot::removeCurve(const QString &name)
{
    m_curves.erase(std::remove_if(m_curves.begin(), m_curves.end(), [&](const Curve &c) { return c.name == name; }),
                   m_curves.end());
    update();
}

void PingPlot::clearCurves()
{
    m_curves.clear();
    update();
}

bool PingPlot::hasCurve(const QString &name) const
{
    return std::any_of(m_curves.begin(), m_curves.end(), [&](const Curve &c) { return c.name == name; });
}

QStringList PingPlot::curveNames() const
{
    QStringList names;
    for (const Curve &curve : m_curves)
        names.append(curve.name);
    return names;
}

QColor PingPlot::curveColor(const QString &name) const
{
    for (const Curve &curve : m_curves) {
        if (curve.name == name)
            return curve.color;
    }
    return {};
}

// --- Диапазоны ---------------------------------------------------------------------------

double PingPlot::padding(double lengthPx) const
{
    return lengthPx > 0 ? std::clamp(1.0 / std::sqrt(lengthPx), 0.02, 0.1) : 0.02;
}

void PingPlot::setXRange(double low, double high)
{
    m_wantX0 = low;
    m_wantX1 = high;
    m_padX = true;
    update();
}

void PingPlot::setYRange(double low, double high)
{
    m_wantY0 = low;
    m_wantY1 = high;
    m_padY = true;
    update();
}

void PingPlot::showAll()
{
    double x0 = std::numeric_limits<double>::infinity(), x1 = -x0, y0 = x0, y1 = -x0;
    for (const Curve &curve : m_curves) {
        for (size_t i = 0; i < curve.x.size(); ++i) {
            if (!std::isfinite(curve.y[i]))
                continue;
            x0 = std::min(x0, curve.x[i]);
            x1 = std::max(x1, curve.x[i]);
            y0 = std::min(y0, curve.y[i]);
            y1 = std::max(y1, curve.y[i]);
        }
    }
    if (!std::isfinite(x0))
        return;
    if (x1 - x0 <= 0) {
        x0 -= 1;
        x1 += 1;
    }
    if (y1 - y0 <= 0) {
        y0 -= 1;
        y1 += 1;
    }
    setXRange(x0, x1);
    setYRange(y0, y1);
}

void PingPlot::resizeEvent(QResizeEvent *event)
{
    QWidget::resizeEvent(event);
    update();
}

QRectF PingPlot::viewRect() const
{
    const double left = 1 + m_textWidth + 5;
    const double bottom = m_textHeight + 2;
    return QRectF(left, 1, std::max(1.0, width() - 1 - left), std::max(1.0, height() - 2 - bottom));
}

QPointF PingPlot::toPixel(const QRectF &view, double x, double y) const
{
    const double dx = m_x1 - m_x0;
    const double dy = m_y1 - m_y0;
    return {view.left() + (dx != 0 ? (x - m_x0) / dx * view.width() : 0),
            view.bottom() - (dy != 0 ? (y - m_y0) / dy * view.height() : 0)};
}

// --- Разметка осей -----------------------------------------------------------------------

QList<PingPlot::Level> PingPlot::tickValues(double low, double high, double sizePx)
{
    if (low > high)
        std::swap(low, high);
    const double dif = high - low;
    if (dif <= 0 || sizePx <= 0)
        return {};
    const double intervals = std::max(2.25, 2.25 * std::sqrt(sizePx / 300.0));
    const double majorMaxSpacing = dif / intervals;
    int exp2 = 0;
    std::frexp(majorMaxSpacing, &exp2);
    double p10unit = std::pow(10.0, std::floor((exp2 - 1) / 3.32192809488736) - 1);
    int majorFactor = 10;
    if (100.0 * p10unit <= majorMaxSpacing) {
        majorFactor = 10;
        p10unit *= 10.0;
    } else {
        for (int factor : {50, 20, 10}) {
            majorFactor = factor;
            if (factor * p10unit <= majorMaxSpacing)
                break;
        }
    }
    QList<double> spacings{majorFactor * p10unit};
    const double minorMinSpacing = 2 * dif / sizePx;
    const QList<int> minorTrials = majorFactor == 10 ? QList<int>{5, 10} : QList<int>{10, 20, 50};
    double minor = 0;
    for (int factor : minorTrials) {
        minor = factor * p10unit;
        if (minor >= minorMinSpacing)
            break;
    }
    spacings.append(minor);
    const QList<int> extraTrials = majorFactor == 10   ? QList<int>{1, 2, 5, 10}
                                   : majorFactor == 20 ? QList<int>{2, 5, 10, 20}
                                                       : QList<int>{5, 10, 50};
    double extra = minor;
    for (int factor : extraTrials) {
        extra = factor * p10unit;
        if (extra >= minorMinSpacing || extra == minor)
            break;
    }
    if (extra < minor)
        spacings.append(extra);

    QList<Level> levels;
    QList<double> seen;
    for (double spacing : spacings) {
        Level level{spacing, {}};
        const double start = std::ceil(low / spacing) * spacing;
        const int count = int((high - start) / spacing) + 1;
        for (int i = 0; i < count; ++i) {
            const double value = start + i * spacing;
            // Деление, уже бывшее на крупном уровне, не повторяется.
            const bool close = std::any_of(seen.begin(), seen.end(),
                                           [&](double v) { return std::abs(v - value) <= spacing * 0.01; });
            if (!close)
                level.values.append(value);
        }
        seen.append(level.values);
        levels.append(level);
    }
    return levels;
}

QString PingPlot::elapsedText(double seconds)
{
    const qint64 total = std::max<qint64>(0, qint64(seconds));
    if (total < 60)
        return QStringLiteral("%1с").arg(total);
    const qint64 minutes = total / 60;
    const qint64 secs = total % 60;
    if (total < 3600)
        return QStringLiteral("%1:%2").arg(minutes, 2, 10, QLatin1Char('0')).arg(secs, 2, 10, QLatin1Char('0'));
    return QStringLiteral("%1:%2:%3")
        .arg(minutes / 60, 2, 10, QLatin1Char('0'))
        .arg(minutes % 60, 2, 10, QLatin1Char('0'))
        .arg(secs, 2, 10, QLatin1Char('0'));
}

QStringList PingPlot::valueStrings(const QList<double> &values, double spacing)
{
    const int places = std::max(0, int(std::ceil(-std::log10(spacing))));
    QStringList strings;
    for (double value : values) {
        if (std::abs(value) < 0.001 || std::abs(value) >= 10000)
            strings.append(QString::number(value, 'g', 6));
        else
            strings.append(QString::number(value, 'f', places));
    }
    return strings;
}

// --- Рисование ---------------------------------------------------------------------------

void PingPlot::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    const QPalette pal = palette();
    const QColor text = pal.color(QPalette::Text);
    p.fillRect(rect(), pal.color(QPalette::Base));
    const QFont tickFont = QGuiApplication::font();
    const QFontMetricsF fm(tickFont);
    p.setFont(tickFont);

    struct Label {
        QRectF rect;
        int flags;
        QString text;
    };
    QList<Label> labels;
    QList<QPair<QPen, QLineF>> ticks;
    QRectF view;

    // Две попытки: если подписи делений не помещаются, место под них растёт.
    for (int pass = 0; pass < 2; ++pass) {
        labels.clear();
        ticks.clear();
        view = viewRect();
        const auto padded = [this](double a, double b, bool pad, double length, double *out0, double *out1) {
            double d = pad ? (b - a) * padding(length) : 0;
            if (pad && d == 0)
                d = 1;
            *out0 = a - d;
            *out1 = b + d;
        };
        padded(m_wantX0, m_wantX1, m_padX, view.width(), &m_x0, &m_x1);
        padded(m_wantY0, m_wantY1, m_padY, view.height(), &m_y0, &m_y1);

        double newTextWidth = m_textWidth;
        double newTextHeight = m_textHeight;
        for (int axis = 0; axis < 2; ++axis) {
            const bool vertical = axis == 0;  // 0 - левая ось (Y), 1 - нижняя (X)
            const double low = vertical ? m_y0 : m_x0;
            const double high = vertical ? m_y1 : m_x1;
            const double length = (vertical ? view.height() : view.width()) + 2;
            const QList<Level> levels = tickValues(low, high, length);
            QList<QList<double>> positions;
            for (int i = 0; i < levels.size(); ++i) {
                positions.append(QList<double>());
                double alpha = 255.0 / (i + 1);
                alpha *= kGridAlpha / 255.0 * std::clamp(0.05 * length / (levels[i].values.size() + 1), 0.0, 1.0);
                QColor color = text;
                color.setAlpha(int(alpha));
                QPen pen(color);
                pen.setCosmetic(true);
                for (double value : levels[i].values) {
                    const QPointF point = toPixel(view, vertical ? m_x0 : value, vertical ? value : m_y0);
                    const double pos = vertical ? point.y() : point.x();
                    const double lo = vertical ? view.top() : view.left();
                    const double hi = vertical ? view.bottom() : view.right();
                    if (pos < lo - 0.5 || pos > hi + 0.5) {
                        positions[i].append(std::nan(""));
                        continue;
                    }
                    positions[i].append(pos);
                    ticks.append({pen, vertical ? QLineF(view.left(), pos, view.right(), pos)
                                                : QLineF(pos, view.top(), pos, view.bottom())});
                }
            }
            // Подписи: крупный уровень всегда, следующие - пока текст не заполнил ось.
            QList<QRectF> textRects;
            double lastSize2 = 0;
            int drawn = 0;
            for (int i = 0; i < std::min<int>(levels.size(), 3); ++i) {
                const QStringList strings = vertical ? valueStrings(levels[i].values, levels[i].spacing)
                                                     : [&] {
                                                           QStringList out;
                                                           for (double v : levels[i].values)
                                                               out.append(elapsedText(v));
                                                           return out;
                                                       }();
                QList<QRectF> rects;
                for (int j = 0; j < strings.size(); ++j) {
                    if (std::isnan(positions[i][j])) {
                        rects.append(QRectF());
                        continue;
                    }
                    QRectF br = fm.boundingRect(QRectF(0, 0, 100, 100), Qt::AlignCenter, strings[j]);
                    br.setHeight(br.height() * 0.8);
                    rects.append(br);
                    textRects.append(br);
                }
                double size = 0;
                double size2 = 0;
                for (const QRectF &r : std::as_const(textRects)) {
                    size += vertical ? r.height() : r.width();
                    size2 = std::max(size2, vertical ? r.width() : r.height());
                }
                if (i > 0) {
                    const double ratio = size / length;
                    bool finished = false;
                    for (const auto &[count, limit] : kTextFillLimits) {
                        if (drawn >= count && ratio >= limit) {
                            finished = true;
                            break;
                        }
                    }
                    if (finished)
                        break;
                }
                lastSize2 = size2;
                for (int j = 0; j < strings.size(); ++j) {
                    if (std::isnan(positions[i][j]))
                        continue;
                    const double pos = positions[i][j];
                    const double w = rects[j].width();
                    const double h = rects[j].height();
                    QRectF r;
                    int flags;
                    QRectF bounds;
                    if (vertical) {
                        r = QRectF(view.left() - 5 - w, pos - h / 2, w, h);
                        flags = Qt::AlignRight | Qt::AlignVCenter;
                        bounds = QRectF(1, view.top(), view.left() - 1, view.height());
                    } else {
                        r = QRectF(pos - w / 2, view.bottom() + 2, w, h);
                        flags = Qt::AlignHCenter | Qt::AlignTop;
                        bounds = QRectF(view.left(), view.bottom(), view.width(), height() - view.bottom());
                    }
                    if (!bounds.contains(r))
                        continue;
                    labels.append({r, flags | Qt::TextDontClip, strings[j]});
                    ++drawn;
                }
            }
            double &textSize = vertical ? newTextWidth : newTextHeight;
            if (lastSize2 > textSize || lastSize2 < textSize - 10)
                textSize = lastSize2;
        }
        if (newTextWidth == m_textWidth && newTextHeight == m_textHeight)
            break;
        m_textWidth = newTextWidth;
        m_textHeight = newTextHeight;
    }

    // Сетка, оси, подписи делений
    p.setRenderHint(QPainter::Antialiasing, false);
    for (const auto &[pen, line] : std::as_const(ticks)) {
        p.setPen(pen);
        p.drawLine(line);
    }
    QPen axisPen(text);
    axisPen.setCosmetic(true);
    p.setPen(axisPen);
    p.drawLine(QPointF(view.left() - 1, view.top() - 1), QPointF(view.left() - 1, view.bottom() + 1));
    p.drawLine(QPointF(view.left() - 1, view.bottom() + 1), QPointF(view.right() + 1, view.bottom() + 1));
    p.setRenderHint(QPainter::TextAntialiasing, true);
    for (const Label &label : std::as_const(labels))
        p.drawText(label.rect, label.flags, label.text);

    // Кривые: линия 2 px с разрывом на NaN, точки 5 px со светлой обводкой
    p.save();
    p.setClipRect(view.adjusted(0, 0, 1, 1));
    for (const Curve &curve : std::as_const(m_curves)) {
        QPen pen(curve.color, 2);
        pen.setCosmetic(true);
        p.setPen(pen);
        QPainterPath path;
        bool open = false;
        for (size_t i = 0; i < curve.x.size(); ++i) {
            if (!std::isfinite(curve.y[i])) {
                open = false;
                continue;
            }
            const QPointF point = toPixel(view, curve.x[i], curve.y[i]);
            if (open)
                path.lineTo(point);
            else
                path.moveTo(point);
            open = true;
        }
        p.drawPath(path);
        QPen symbolPen(QColor(200, 200, 200));
        symbolPen.setCosmetic(true);
        p.setPen(symbolPen);
        p.setBrush(curve.color);
        for (size_t i = 0; i < curve.x.size(); ++i) {
            if (std::isfinite(curve.y[i]))
                p.drawEllipse(toPixel(view, curve.x[i], curve.y[i]), 2.5, 2.5);
        }
        p.setBrush(Qt::NoBrush);
    }
    p.restore();

    // Легенда в 30 px от левого верхнего угла вида: поля 9 px, образец 20×20, промежуток 5 px,
    // подпись 9 pt с полями 4 px. Пустая легенда - рамка 18×18.
    QFont legendFont = tickFont;
    legendFont.setPointSizeF(9);
    const QFontMetricsF lfm(legendFont);
    const double row = std::max(20.0, lfm.height() + 8);
    double textWidth = 0;
    for (const Curve &curve : std::as_const(m_curves))
        textWidth = std::max(textWidth, lfm.horizontalAdvance(curve.name));
    const QRectF box(view.left() + 30, view.top() + 30,
                     m_curves.isEmpty() ? 18 : 9 + 20 + 5 + 4 + textWidth + 4 + 9,
                     m_curves.isEmpty() ? 18 : 9 + row * m_curves.size() + 9);
    p.setPen(pal.color(QPalette::Mid));
    p.setBrush(pal.color(QPalette::Window));
    p.drawRect(box);
    p.setBrush(Qt::NoBrush);
    p.setFont(legendFont);
    for (int i = 0; i < m_curves.size(); ++i) {
        const Curve &curve = m_curves[i];
        const double top = box.top() + 9 + i * row + (row - 20) / 2;
        QPen pen(curve.color, 2);
        pen.setCosmetic(true);
        p.setPen(pen);
        p.drawLine(QPointF(box.left() + 9, top + 11), QPointF(box.left() + 29, top + 11));
        QPen symbolPen(QColor(200, 200, 200));
        symbolPen.setCosmetic(true);
        p.setPen(symbolPen);
        p.setBrush(curve.color);
        p.drawEllipse(QPointF(box.left() + 19, top + 10), 2.5, 2.5);
        p.setBrush(Qt::NoBrush);
        p.setPen(text);
        p.drawText(QRectF(box.left() + 9 + 20 + 5 + 4, box.top() + 9 + i * row, textWidth + 1, row),
                   Qt::AlignLeft | Qt::AlignVCenter, curve.name);
    }
}

// --- Мышь ---------------------------------------------------------------------------------

void PingPlot::mousePressEvent(QMouseEvent *event)
{
    if (event->button() == Qt::LeftButton && viewRect().contains(event->position())) {
        m_dragging = true;
        m_dragFrom = event->position().toPoint();
        event->accept();
        return;
    }
    QWidget::mousePressEvent(event);
}

void PingPlot::mouseMoveEvent(QMouseEvent *event)
{
    if (!m_dragging) {
        QWidget::mouseMoveEvent(event);
        return;
    }
    const QRectF view = viewRect();
    const QPoint delta = event->position().toPoint() - m_dragFrom;
    m_dragFrom = event->position().toPoint();
    const double dx = -delta.x() * (m_x1 - m_x0) / view.width();
    const double dy = delta.y() * (m_y1 - m_y0) / view.height();
    m_wantX0 = m_x0 + dx;
    m_wantX1 = m_x1 + dx;
    m_wantY0 = m_y0 + dy;
    m_wantY1 = m_y1 + dy;
    m_padX = m_padY = false;
    update();
}

void PingPlot::mouseReleaseEvent(QMouseEvent *event)
{
    if (event->button() == Qt::LeftButton)
        m_dragging = false;
    QWidget::mouseReleaseEvent(event);
}

void PingPlot::wheelEvent(QWheelEvent *event)
{
    const QRectF view = viewRect();
    if (!view.contains(event->position())) {
        QWidget::wheelEvent(event);
        return;
    }
    // Как у pyqtgraph: 1.02^(-шаг/8), центр масштаба - точка под курсором.
    const double scale = std::pow(1.02, -event->angleDelta().y() / 8.0);
    const double cx = m_x0 + (event->position().x() - view.left()) / view.width() * (m_x1 - m_x0);
    const double cy = m_y0 + (view.bottom() - event->position().y()) / view.height() * (m_y1 - m_y0);
    m_wantX0 = cx + (m_x0 - cx) * scale;
    m_wantX1 = cx + (m_x1 - cx) * scale;
    m_wantY0 = cy + (m_y0 - cy) * scale;
    m_wantY1 = cy + (m_y1 - cy) * scale;
    m_padX = m_padY = false;
    update();
    event->accept();
}

void PingPlot::contextMenuEvent(QContextMenuEvent *event)
{
    QMenu menu(this);
    QAction *all = menu.addAction(QStringLiteral("Показать всё"));
    connect(all, &QAction::triggered, this, &PingPlot::showAll);
    menu.exec(event->globalPos());
}

} // namespace dno
