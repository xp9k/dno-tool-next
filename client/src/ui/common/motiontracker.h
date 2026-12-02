#pragma once

#include <QList>
#include <QPixmap>
#include <QTimer>
#include <QWidget>

#include <array>
#include <random>

namespace dno {

// Дисплей трекера сканирования: декоративная развёртка, отметки ответивших хостов и
// счётчик найденных. Лёгкая анимация в GUI-потоке, сетевых операций и звука нет.
class MotionTracker : public QWidget
{
    Q_OBJECT

public:
    static constexpr int MaxContacts = 48;

    explicit MotionTracker(QWidget *parent = nullptr);
    QSize sizeHint() const override { return {104, 104}; }

    // Новая сессия: сброс отметок и запуск развёртки.
    void start();
    // Заморозить последний кадр без таймера.
    void stop();
    void reset();
    void setCount(int count);
    // Стабильная декоративная позиция по имени хоста; не больше MaxContacts отметок.
    void addContact(const QString &host);

    bool isActive() const { return m_active; }
    int count() const { return m_count; }
    int contactCount() const { return static_cast<int>(m_contacts.size()); }
    bool timerActive() const { return m_timer.isActive(); }

protected:
    void paintEvent(QPaintEvent *event) override;
    void showEvent(QShowEvent *event) override;
    void hideEvent(QHideEvent *event) override;

private:
    struct Contact {
        QString host;
        double angle;
        double radius;
        double appeared;
    };
    struct Flash {
        double started;
        double duration;
    };

    void tick();
    void advanceSections(double elapsed);
    double sectionStrength(int index, double elapsed) const;
    void drawCounter(QPainter &painter) const;

    bool m_active = false;
    double m_started = 0;
    double m_elapsed = 0;
    int m_count = 0;
    QList<Contact> m_contacts;
    std::mt19937 m_random;
    std::array<Flash, 4> m_flashes;
    double m_nextSectionAt = 0;
    QTimer m_timer;
    QPixmap m_background;
    QPixmap m_overlay;
    std::array<QPixmap, 4> m_sections;
    QPixmap m_contactImage;
};

} // namespace dno
