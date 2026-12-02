#include "ui/common/motiontracker.h"

#include <QCryptographicHash>
#include <QElapsedTimer>
#include <QImage>
#include <QPainter>
#include <QPainterPath>
#include <QRadialGradient>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace dno {

namespace {

constexpr double Pi = 3.14159265358979323846;
constexpr int ScreenSize = 320;
constexpr double CenterX = 160.0;
constexpr double CenterY = 249.0;
constexpr double Range = 214.0;
constexpr double Period = 0.9;
const QColor Ink(0x91, 0xff, 0x7c);

double radians(double degrees)
{
    return degrees * Pi / 180.0;
}

double monotonic()
{
    static QElapsedTimer clock = [] {
        QElapsedTimer timer;
        timer.start();
        return timer;
    }();
    return static_cast<double>(clock.nsecsElapsed()) / 1e9;
}

QPointF point(double angle, double radius)
{
    return {CenterX + std::sin(angle) * radius, CenterY - std::cos(angle) * radius};
}

QRectF arcRect(double radius)
{
    return {CenterX - radius, CenterY - radius, radius * 2, radius * 2};
}

QPainterPath screenClip()
{
    QPainterPath clip;
    clip.addRoundedRect(QRectF(0, 0, ScreenSize, ScreenSize), 21, 21);
    return clip;
}

QColor withAlpha(QColor color, int alpha)
{
    color.setAlpha(alpha);
    return color;
}

// Мягкое свечение шкал сохраняется в статическом слое.
void drawGlowingPath(QPainter &painter, const QPainterPath &path, double width)
{
    const std::array<std::pair<double, int>, 4> layers{{{6, 8}, {3, 16}, {1.2, 28}, {0, 166}}};
    for (const auto &[extra, alpha] : layers) {
        painter.setPen(QPen(withAlpha(Ink, alpha), width + extra));
        painter.drawPath(path);
    }
}

// Широкий веер, двойная дуга и служебные поля экрана.
QPixmap makeBackground()
{
    QPixmap image(ScreenSize * 2, ScreenSize * 2);
    image.fill(Qt::transparent);
    QPainter painter(&image);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.scale(2, 2);
    painter.setClipPath(screenClip());
    QRadialGradient background(160, 164, 227, 154, 180, 18);
    background.setColorAt(0, QColor(0x12, 0x3c, 0x14));
    background.setColorAt(0.62, QColor(0x0a, 0x22, 0x0c));
    background.setColorAt(1, QColor(0x02, 0x06, 0x03));
    painter.fillRect(QRectF(0, 0, ScreenSize, ScreenSize), background);
    for (const auto &[radius, width] : std::array<std::pair<double, double>, 2>{{{Range, 1.9}, {Range - 7, 1.65}}}) {
        QPainterPath path;
        path.arcMoveTo(arcRect(radius), 45);
        path.arcTo(arcRect(radius), 45, 90);
        drawGlowingPath(painter, path, width);
    }
    for (const double fraction : {0.25, 0.50, 0.75}) {
        QPen pen(QColor(145, 255, 124, 166), 1.65);
        pen.setDashPattern({6 / 1.65, 5 / 1.65});
        painter.setPen(pen);
        painter.drawArc(arcRect(Range * fraction), 45 * 16, 90 * 16);
    }
    for (const double degrees : {-45.0, -22.5, 0.0, 22.5, 45.0}) {
        QPainterPath path(QPointF(CenterX, CenterY));
        path.lineTo(point(radians(degrees), Range));
        drawGlowingPath(painter, path, 1.65);
    }
    painter.setPen(QPen(QColor(145, 255, 124, 166), 0.8));
    painter.drawLine(QPointF(CenterX, CenterY), QPointF(CenterX, 22));
    QPainterPath marker(QPointF(157, 19));
    marker.lineTo(163, 19);
    marker.lineTo(160, 25);
    marker.closeSubpath();
    painter.fillPath(marker, QColor(145, 255, 124, 166));
    painter.setPen(QPen(QColor(50, 122, 53, 138), 0.7));
    painter.drawRoundedRect(QRectF(22, 24, 276, 277), 17, 17);
    painter.fillRect(QRectF(27, 243, 35, 17), QColor(145, 255, 124, 117));
    painter.fillRect(QRectF(27, 265, 35, 17), QColor(145, 255, 124, 51));
    QFont font(QStringLiteral("Consolas"));
    font.setPixelSize(17);
    painter.setFont(font);
    painter.setPen(QColor(0x03, 0x10, 0x06));
    painter.drawText(QRectF(27, 242, 31, 18), Qt::AlignRight, QStringLiteral("1"));
    painter.setPen(QColor(145, 255, 124, 178));
    painter.drawText(QRectF(27, 264, 31, 18), Qt::AlignRight, QStringLiteral("2"));
    font.setPixelSize(14);
    painter.setFont(font);
    const QStringList labels{QStringLiteral("ATT"), QStringLiteral("SUS"), QStringLiteral("DEC")};
    for (int index = 0; index < labels.size(); ++index)
        painter.drawText(QPointF(266, 259 + index * 16), labels[index]);
    font.setPixelSize(8);
    painter.setFont(font);
    painter.setPen(QColor(145, 255, 124, 153));
    painter.drawText(QPointF(26, 237), QStringLiteral("HOSTS"));
    painter.end();
    return image;
}

// Неподвижная текстура экрана и виньетка поверх светящихся элементов.
QPixmap makeOverlay()
{
    QPixmap image(ScreenSize * 2, ScreenSize * 2);
    image.fill(Qt::transparent);
    QPainter painter(&image);
    painter.scale(2, 2);
    painter.setClipPath(screenClip());
    // Шум с постоянным зерном: картинка одинакова при каждом запуске.
    std::mt19937 noise(721032);
    QImage texture(ScreenSize, ScreenSize, QImage::Format_Grayscale8);
    for (int y = 0; y < ScreenSize; ++y) {
        uchar *line = texture.scanLine(y);
        for (int x = 0; x < ScreenSize; ++x)
            line[x] = static_cast<uchar>(noise() & 0xff);
    }
    painter.setOpacity(0.025);
    painter.drawImage(QPointF(0, 0), texture);
    painter.setOpacity(1);
    painter.setPen(QPen(QColor(0, 0, 0, 41), 0.7));
    for (int y = 1; y < ScreenSize; y += 2)
        painter.drawLine(QPointF(0, y), QPointF(ScreenSize, y));
    QRadialGradient vignette(160, 160, 210, 160, 153, 91);
    vignette.setColorAt(0, QColor(0, 0, 0, 0));
    vignette.setColorAt(1, QColor(0, 0, 0, 133));
    painter.fillRect(QRectF(0, 0, ScreenSize, ScreenSize), vignette);
    painter.end();
    return image;
}

// Четверть кольца с постоянным углом и небольшим зазором по краям.
QPainterPath sectionPath(int index)
{
    const double gap = 0.035 * 180.0 / Pi;
    const double start = 45 - index * 90 - gap;
    const double span = -90 + gap * 2;
    QPainterPath path;
    path.arcMoveTo(arcRect(48), start);
    path.arcTo(arcRect(48), start, span);
    path.arcTo(arcRect(28), start + span, -span);
    path.closeSubpath();
    return path;
}

QPixmap makeSectionImage(int index)
{
    QPixmap image(240, 240);
    image.fill(Qt::transparent);
    QPainter painter(&image);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.scale(2, 2);
    painter.translate(60 - CenterX, 60 - CenterY);
    const QPainterPath path = sectionPath(index);
    for (const auto &[width, alpha] : std::array<std::pair<double, int>, 3>{{{12, 4}, {8, 8}, {4, 18}}}) {
        painter.setPen(QPen(QColor(145, 255, 124, alpha), width));
        painter.drawPath(path);
    }
    painter.fillPath(path, Ink);
    painter.end();
    return image;
}

QPixmap makeContactImage()
{
    QPixmap image(96, 96);
    image.fill(Qt::transparent);
    QPainter painter(&image);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.scale(2, 2);
    QRadialGradient halo(24, 24, 17.4);
    halo.setColorAt(0, QColor(112, 255, 87, 130));
    halo.setColorAt(0.35, QColor(112, 255, 87, 70));
    halo.setColorAt(1, QColor(80, 255, 65, 0));
    painter.setPen(Qt::NoPen);
    painter.setBrush(halo);
    painter.drawEllipse(QPointF(24, 24), 17.4, 17.4);
    painter.setBrush(Ink);
    painter.drawEllipse(QPointF(24, 24), 5.8, 5.8);
    painter.end();
    return image;
}

} // namespace

MotionTracker::MotionTracker(QWidget *parent) : QWidget(parent), m_random(std::random_device{}())
{
    setFixedSize(104, 104);
    setAccessibleName(QStringLiteral("Трекер сканирования"));
    setToolTip(QStringLiteral("Трекер сканирования · число найденных хостов\n"
                              "Отметки соответствуют ответам хостов. Положение условное, не расстояние."));
    m_flashes.fill({-std::numeric_limits<double>::infinity(), 1.0});
    m_timer.setInterval(33);
    connect(&m_timer, &QTimer::timeout, this, &MotionTracker::tick);
    m_background = makeBackground();
    m_overlay = makeOverlay();
    for (int i = 0; i < 4; ++i)
        m_sections[i] = makeSectionImage(i);
    m_contactImage = makeContactImage();
}

void MotionTracker::start()
{
    reset();
    m_started = monotonic();
    m_active = true;
    advanceSections(0.0);
    if (isVisible())
        m_timer.start();
    update();
}

void MotionTracker::stop()
{
    if (m_active)
        m_elapsed = monotonic() - m_started;
    m_active = false;
    m_timer.stop();
    update();
}

void MotionTracker::reset()
{
    stop();
    m_elapsed = 0;
    m_count = 0;
    m_contacts.clear();
    m_flashes.fill({-std::numeric_limits<double>::infinity(), 1.0});
    m_nextSectionAt = 0;
    update();
}

void MotionTracker::tick()
{
    // Случайное состояние меняется только по таймеру, не при перерисовке.
    if (m_active) {
        advanceSections(monotonic() - m_started);
        update();
    }
}

void MotionTracker::advanceSections(double elapsed)
{
    if (elapsed < m_nextSectionAt)
        return;
    const int index = std::uniform_int_distribution<int>(0, 3)(m_random);
    m_flashes[index] = {elapsed, std::uniform_real_distribution<double>(0.65, 1.3)(m_random)};
    m_nextSectionAt = elapsed + std::uniform_real_distribution<double>(0.48, 1.18)(m_random);
}

double MotionTracker::sectionStrength(int index, double elapsed) const
{
    const Flash &flash = m_flashes[index];
    const double age = elapsed - flash.started;
    if (age < 0 || age >= flash.duration)
        return 0.0;
    return std::min(1.0, age / 0.065) * std::pow(1 - age / flash.duration, 0.65);
}

void MotionTracker::setCount(int count)
{
    m_count = std::max(0, count);
    update();
}

void MotionTracker::addContact(const QString &host)
{
    if (!m_active)
        return;
    for (qsizetype i = 0; i < m_contacts.size(); ++i) {
        if (m_contacts[i].host == host) {
            m_contacts.move(i, m_contacts.size() - 1);
            return;
        }
    }
    const QByteArray digest = QCryptographicHash::hash(host.toUtf8(), QCryptographicHash::Sha256);
    const double angle = radians(-35 + static_cast<uchar>(digest[0]) / 255.0 * 70);
    const double radius = Range * (0.20 + static_cast<uchar>(digest[1]) / 255.0 * 0.74);
    m_contacts.append({host, angle, radius, monotonic() - m_started});
    while (m_contacts.size() > MaxContacts)
        m_contacts.removeFirst();
}

void MotionTracker::showEvent(QShowEvent *event)
{
    QWidget::showEvent(event);
    if (m_active)
        m_timer.start();
}

void MotionTracker::hideEvent(QHideEvent *event)
{
    m_timer.stop();
    QWidget::hideEvent(event);
}

void MotionTracker::paintEvent(QPaintEvent *)
{
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setRenderHint(QPainter::SmoothPixmapTransform);
    painter.scale(width() / double(ScreenSize), height() / double(ScreenSize));
    painter.setClipPath(screenClip());
    const QRectF screen(0, 0, ScreenSize, ScreenSize);
    painter.drawPixmap(screen, m_background, QRectF(m_background.rect()));
    const double elapsed = m_active ? monotonic() - m_started : m_elapsed;
    const double sweepRadius = std::fmod(elapsed, Period) / Period * Range;
    if (m_active || m_elapsed > 0) {
        // Дуга расходится по дальности; затухающий след остаётся внутри неё.
        const double phase = std::fmod(elapsed, Period) / Period;
        const double fade = std::min({1.0, phase * 14, (1 - phase) * 10});
        for (int tail = 16; tail >= 0; tail -= 2) {
            const double radius = sweepRadius - tail;
            if (radius <= 0)
                continue;
            painter.setPen(QPen(QColor(145, 255, 124, int((1 - tail / 18.0) * 22 * fade)), 1.6));
            painter.drawArc(arcRect(radius), 45 * 16, 90 * 16);
        }
        painter.setPen(QPen(QColor(186, 255, 154, int(122 * fade)), 1.05));
        painter.drawArc(arcRect(sweepRadius), 45 * 16, 90 * 16);
    }
    // Углы четырёх секций постоянны; случайно меняются только их яркости.
    for (int index = 0; index < 4; ++index) {
        painter.setOpacity(0.035 + sectionStrength(index, elapsed) * 0.74);
        painter.drawPixmap(QRectF(CenterX - 60, CenterY - 60, 120, 120), m_sections[index],
                           QRectF(m_sections[index].rect()));
    }
    for (const Contact &contact : m_contacts) {
        // Новая отметка ждёт первого прохода дуги после ответа хоста.
        const double crossing = contact.radius / Range * Period;
        double firstPass = std::floor(contact.appeared / Period) * Period + crossing;
        if (firstPass < contact.appeared)
            firstPass += Period;
        if (elapsed < firstPass)
            continue;
        const double age = std::fmod(elapsed - firstPass, Period);
        const double strength = 0.14 + 0.86 * std::exp(-age / Period * 4.8);
        const QPointF at = point(contact.angle, contact.radius);
        painter.setOpacity(strength);
        painter.drawPixmap(QRectF(at.x() - 24, at.y() - 24, 48, 48), m_contactImage, QRectF(m_contactImage.rect()));
    }
    painter.setOpacity(1);
    painter.drawPixmap(screen, m_overlay, QRectF(m_overlay.rect()));
    drawCounter(painter);
    painter.end();
}

void MotionTracker::drawCounter(QPainter &painter) const
{
    // Сегментные цифры в характере дисплея показывают число хостов.
    const QString digits = QString::number(m_count).rightJustified(3, QLatin1Char('0'));
    painter.save();
    painter.translate(25, 290);
    const double scale = 0.8 * std::min(24 / 16.0, 82.0 / (digits.size() * 14));
    painter.scale(scale, scale);
    static const char *segments[] = {"abcdef", "bc", "abged", "abgcd", "fgbc", "afgcd", "afgecd", "abc", "abcdefg", "abfgcd"};
    struct Line {
        char name;
        double x1, y1, x2, y2;
    };
    static const Line lines[] = {{'a', 2, 0, 9, 0}, {'b', 10, 1, 10, 7}, {'c', 10, 9, 10, 15}, {'d', 2, 16, 9, 16},
                                 {'e', 1, 9, 1, 15}, {'f', 1, 1, 1, 7},   {'g', 2, 8, 9, 8}};
    for (int index = 0; index < digits.size(); ++index) {
        const char *lit = segments[digits[index].digitValue()];
        for (const Line &line : lines) {
            const bool on = std::strchr(lit, line.name) != nullptr;
            const QPointF start(index * 14 + line.x1, line.y1);
            const QPointF end(index * 14 + line.x2, line.y2);
            if (on) {
                painter.setPen(QPen(QColor(145, 255, 124, 65), 3.5));
                painter.drawLine(start, end);
            }
            painter.setPen(QPen(on ? QColor(0xc2, 0xff, 0xb0) : QColor(0x10, 0x2c, 0x16), 1.6, Qt::SolidLine, Qt::SquareCap));
            painter.drawLine(start, end);
        }
    }
    painter.restore();
}

} // namespace dno
