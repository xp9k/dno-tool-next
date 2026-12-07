#pragma once

// Ход с простой анимацией: косые полосы бегут по заполненной части полосы, пока работа идёт;
// при неизвестном объёме (всего = 0) бледные полосы бегут по всей полосе. Один таймер
// (FlowAnimator) на окно: тикает только при активной работе, виды и полосы перерисовываются по
// его сигналу; advance() - шаг без таймера (тесты).

#include "ui/common/progressdelegate.h"

#include <QObject>
#include <QPointer>
#include <QProgressBar>

class QPainter;
class QTimer;

namespace dno {

// Косые полосы в area со сдвигом phase (пиксели) цветом color.
void paintFlowStripes(QPainter *painter, const QRectF &area, int phase, const QColor &color);

class FlowAnimator : public QObject
{
    Q_OBJECT

public:
    static constexpr int Interval = 33;
    static constexpr int Period = 16;

    explicit FlowAnimator(QObject *parent = nullptr);

    int phase() const { return m_phase; }
    void setActive(bool active);
    bool isActive() const;
    void advance();

signals:
    void ticked();

private:
    QTimer *m_timer;
    int m_phase = 0;
};

// Полоса хода в ячейке (ProgressDelegate) с полосами: activeRole = true - работа идёт.
class FlowProgressDelegate : public ProgressDelegate
{
public:
    FlowProgressDelegate(int role, int activeRole, FlowAnimator *animator, QObject *parent = nullptr,
                         const QMargins &padding = {});

    void paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const override;

private:
    int m_activeRole;
    QPointer<FlowAnimator> m_animator;
};

class FlowProgressBar : public QProgressBar
{
public:
    explicit FlowProgressBar(FlowAnimator *animator, QWidget *parent = nullptr);

    void setFlowing(bool flowing);
    bool isFlowing() const { return m_flowing; }

protected:
    void paintEvent(QPaintEvent *event) override;

private:
    QPointer<FlowAnimator> m_animator;
    bool m_flowing = false;
};

} // namespace dno
