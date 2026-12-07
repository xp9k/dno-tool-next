#pragma once

// Разметка дисков полосами, как в программах разметки: строка на диск (подпись и полоса),
// ширина отрезка - по размеру (не уже MinWidth), цвет - по ФС, смешанный с фоном темы, занятая
// часть темнее. Недоступные разделы заштрихованы, выбранные - в рамке выделения; в режиме плана
// новые разделы зелёные, место, освобождаемое сжатием, - зелёная штриховка, заменяемые - красная
// рамка. Щелчок по отрезку - segmentClicked(ключ).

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

    explicit PartitionBarWidget(QWidget *parent = nullptr);

    void setDisks(const QList<PartitionDisk> &disks);
    const QList<PartitionDisk> &disks() const { return m_disks; }
    void setPlaceholder(const QString &text);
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

protected:
    void paintEvent(QPaintEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    bool event(QEvent *event) override;

private:
    int rowHeight() const;
    QRect barRect(int disk) const;
    void paintSegment(QPainter &painter, const QRect &rect, const PartitionSegment &segment) const;

    QList<PartitionDisk> m_disks;
    QString m_placeholder;
};

} // namespace dno
