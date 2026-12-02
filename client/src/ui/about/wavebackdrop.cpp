#include "ui/about/wavebackdrop.h"

#include <QLinearGradient>
#include <QPainter>
#include <QPainterPath>

#include <algorithm>
#include <cmath>

namespace dno {

namespace {

constexpr int FrameMs = 33;
constexpr int PointStep = 6;
constexpr double Pi = 3.14159265358979323846;

// Слой: высота гребня (доля высоты), амплитуда (px), длина волны (px), скорость (рад/с),
// сдвиг фазы, непрозрачность, сдвиг оттенка (градусы).
struct Layer {
    double crest, amplitude, wavelength, speed, phase, alpha;
    int hueShift;
};
constexpr Layer Layers[] = {
    {0.62, 10.0, 260.0, 0.55, 0.0, 0.14, -38},
    {0.69, 13.0, 190.0, -0.80, 1.7, 0.19, 26},
    {0.76, 11.0, 310.0, 1.05, 3.1, 0.25, -12},
    {0.84, 9.0, 150.0, -1.35, 4.4, 0.33, 0},
};

QColor shiftHue(const QColor &color, int degrees)
{
    int hue = 0, saturation = 0, value = 0, alpha = 0;
    color.getHsv(&hue, &saturation, &value, &alpha);
    if (hue < 0)  // серый цвет без оттенка
        return color;
    return QColor::fromHsv(((hue + degrees) % 360 + 360) % 360, saturation, value);
}

} // namespace

WaveBackdrop::WaveBackdrop(QWidget *parent, std::function<double()> levelSource)
    : QWidget(parent), m_levelSource(std::move(levelSource))
{
    setAttribute(Qt::WA_TransparentForMouseEvents, true);
    m_clock.start();
    m_timer.setInterval(FrameMs);
    connect(&m_timer, &QTimer::timeout, this, qOverload<>(&QWidget::update));
}

void WaveBackdrop::showEvent(QShowEvent *event)
{
    QWidget::showEvent(event);
    m_timer.start();
}

void WaveBackdrop::hideEvent(QHideEvent *event)
{
    m_timer.stop();
    QWidget::hideEvent(event);
}

double WaveBackdrop::nextLevel()
{
    const double target = m_levelSource ? std::clamp(m_levelSource(), 0.0, 1.0) : 0.0;
    // Быстрый подъём и плавный спад, как у стрелочного индикатора.
    const double factor = target > m_level ? 0.45 : 0.08;
    m_level += (target - m_level) * factor;
    return m_level;
}

void WaveBackdrop::paintEvent(QPaintEvent *)
{
    const int width = this->width();
    const int height = this->height();
    if (width <= 0 || height <= 0)
        return;
    const double seconds = m_clock.elapsed() / 1000.0;
    const double level = nextLevel();
    const double swell = 0.75 + 1.6 * level;

    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing, true);
    const QColor accent = palette().color(QPalette::Highlight);

    QLinearGradient glow(0, height * 0.5, 0, height);
    QColor glowColor(accent);
    glowColor.setAlphaF(0.0);
    glow.setColorAt(0.0, glowColor);
    glowColor.setAlphaF(float(0.10 + 0.10 * level));
    glow.setColorAt(1.0, glowColor);
    painter.fillRect(0, int(height * 0.5), width, height, glow);

    const int layerCount = int(std::size(Layers));
    for (int index = 0; index < layerCount; ++index) {
        const Layer &layer = Layers[index];
        const QColor color = shiftHue(accent, layer.hueShift);
        const double base = height * layer.crest;
        const double k = 2.0 * Pi / layer.wavelength;
        const double t = seconds * layer.speed + layer.phase;
        const double amp = layer.amplitude * swell;
        QPainterPath crestLine;
        double x = 0.0;
        while (true) {
            const double y = base + amp * std::sin(k * x + t) + amp * 0.35 * std::sin(k * 2.3 * x - t * 1.7 + index);
            if (x == 0.0)
                crestLine.moveTo(x, y);
            else
                crestLine.lineTo(x, y);
            if (x >= width)
                break;
            x = std::min(double(width), x + PointStep);
        }
        QPainterPath path(crestLine);
        path.lineTo(width, height);
        path.lineTo(0, height);
        path.closeSubpath();

        QLinearGradient fill(0, base - amp, 0, height);
        QColor top(color);
        top.setAlphaF(float(layer.alpha));
        QColor bottom(color);
        bottom.setAlphaF(float(layer.alpha * 0.35));
        fill.setColorAt(0.0, top);
        fill.setColorAt(1.0, bottom);
        painter.setPen(Qt::NoPen);
        painter.setBrush(fill);
        painter.drawPath(path);

        if (index == layerCount - 1) {
            QColor edge(color);
            edge.setAlphaF(float(0.45 + 0.35 * level));
            painter.setPen(QPen(edge, 1.4));
            painter.setBrush(Qt::NoBrush);
            painter.drawPath(crestLine);
        }
    }
}

} // namespace dno
