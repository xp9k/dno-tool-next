#pragma once

// Разметка дисков полосами, как в программах разметки: строка на диск (подпись и полоса),
// ширина отрезка - по размеру (не уже MinWidth), цвет - по ФС, смешанный с фоном темы, занятая
// часть темнее. Недоступные разделы заштрихованы, выбранные - в рамке выделения; в режиме плана
// новые разделы зелёные, место, освобождаемое сжатием, - зелёная штриховка, заменяемые - красная
// рамка. Щелчок по отрезку - segmentClicked(ключ).
// Край раздела с пределами (resizable) тянется мышью: правый меняет размер, левый - начало (movable),
// раздел постоянного размера левый край передвигает целиком. Пока край тянется, раздел рисуется на
// новом месте поверх полосы, размер и место - во всплывающей подсказке; отпускание - segmentResized
// (начало и размер кратны 1 МиБ, конец может совпасть с концом свободного места), Esc отменяет.

#include <QList>
#include <QString>
#include <QWidget>

namespace dno {

struct PartitionSegment {
    enum Kind { Partition, Free, Created, Released };
    QString key;
    QString text;
    QString toolTip;
    QString fstype;
    qint64 start = 0;
    qint64 size = 0;
    qint64 used = -1;
    Kind kind = Partition;
    bool unavailable = false;
    bool selected = false;
    bool replaced = false;
    // Пределы изменения мышью: начало не раньше minStart, конец не дальше maxEnd, размер от minSize
    // до maxSize.
    bool resizable = false;
    bool movable = false;
    qint64 minStart = 0;
    qint64 maxEnd = 0;
    qint64 minSize = 0;
    qint64 maxSize = 0;
};

struct PartitionDisk {
    QString title;
    qint64 size = 0;
    QList<PartitionSegment> segments;
};

class PartitionBarWidget : public QWidget
{
    Q_OBJECT

public:
    static constexpr int MinWidth = 8;
    static constexpr int BarHeight = 30;
    // Полуширина области захвата края (пиксели).
    static constexpr int Grip = 4;
    static constexpr qint64 Align = 1024 * 1024;

    explicit PartitionBarWidget(QWidget *parent = nullptr);

    void setDisks(const QList<PartitionDisk> &disks);
    const QList<PartitionDisk> &disks() const { return m_disks; }
    void setPlaceholder(const QString &text);
    // Края не тянутся (идёт запуск): отрезки остаются, перетаскивание прерывается.
    void setInteractive(bool interactive);
    bool isDragging() const { return m_drag.disk >= 0; }
    // Область захвата края: точка чуть внутри отрезка у его левого или правого края.
    QPoint edgePoint(int disk, int segment, bool left) const;
    // Отрезок под точкой (ключ) и его прямоугольник; пусто - мимо.
    QString keyAt(const QPoint &pos) const;
    QRect segmentRect(int disk, int segment) const;
    static QColor fsColor(const QString &fstype);
    // Ширины отрезков полосы шириной width (не уже MinWidth, сумма - width).
    static QList<int> segmentWidths(const QList<PartitionSegment> &segments, int width);

    QSize sizeHint() const override;
    QSize minimumSizeHint() const override;

signals:
    void segmentClicked(const QString &key);
    void segmentResized(const QString &key, qint64 start, qint64 size);

protected:
    void paintEvent(QPaintEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;
    void leaveEvent(QEvent *event) override;
    bool event(QEvent *event) override;

private:
    int rowHeight() const;
    QRect barRect(int disk) const;
    void paintSegment(QPainter &painter, const QRect &rect, const PartitionSegment &segment) const;
    // Край под точкой: диск, отрезок, левый ли; false - мимо.
    bool edgeAt(const QPoint &pos, int *disk, int *segment, bool *left) const;
    // Положение байта диска на полосе (по отрезкам; между отрезками - ближайшая граница).
    double byteX(int disk, qint64 byte) const;
    // Перевод между точкой и байтом при перетаскивании: ломаная через границы места и раздела.
    qint64 dragByte(double x) const;
    double dragX(qint64 byte) const;
    void dragTo(double x);
    void cancelDrag();
    QString dragText() const;

    struct Drag {
        int disk = -1;
        int segment = -1;
        bool left = false;
        bool moved = false;
        double pressX = 0;
        qint64 start = 0;      // раздел до перетаскивания
        qint64 size = 0;
        qint64 newStart = 0;   // раздел сейчас
        qint64 newSize = 0;
        QList<QPair<double, qint64>> anchors;  // (x, байт) по возрастанию
    };

    QList<PartitionDisk> m_disks;
    QString m_placeholder;
    Drag m_drag;
    bool m_interactive = true;
};

} // namespace dno
