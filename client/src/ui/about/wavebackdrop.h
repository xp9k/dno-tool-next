#pragma once

// Анимированный фон из волн для окна «О программе». Виджет лежит под остальными дочерними
// виджетами окна и пропускает мышь. Цвета берутся из палитры (Highlight и соседние оттенки),
// поэтому фон подходит и к светлой, и к тёмной теме. Источник уровня (0..1) раскачивает волны
// в такт музыке. Таймер работает, только пока окно видно.

#include <QElapsedTimer>
#include <QTimer>
#include <QWidget>

#include <functional>

namespace dno {

class WaveBackdrop : public QWidget
{
    Q_OBJECT

public:
    explicit WaveBackdrop(QWidget *parent, std::function<double()> levelSource = {});

    void setLevelSource(std::function<double()> source) { m_levelSource = std::move(source); }
    void stop() { m_timer.stop(); }
    bool isAnimating() const { return m_timer.isActive(); }
    double level() const { return m_level; }

protected:
    void showEvent(QShowEvent *event) override;
    void hideEvent(QHideEvent *event) override;
    void paintEvent(QPaintEvent *event) override;

private:
    double nextLevel();

    std::function<double()> m_levelSource;
    double m_level = 0.0;
    QElapsedTimer m_clock;
    QTimer m_timer;
};

} // namespace dno
