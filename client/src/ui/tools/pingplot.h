#pragma once

// График задержек пингера: кривые с разрывом на «нет ответа» (NaN), сетка и подписи делений
// с разметкой по тому же алгоритму, что у pyqtgraph (уровни делений, прозрачность сетки,
// отступ диапазона), легенда в левом верхнем углу. Подписи делений - шрифтом приложения.
// Мышь: перетаскивание сдвигает вид, колесо масштабирует вокруг курсора, меню - «Показать всё».

#include <QColor>
#include <QList>
#include <QStringList>
#include <QString>
#include <QWidget>

#include <deque>
#include <vector>

namespace dno {

class PingPlot : public QWidget
{
    Q_OBJECT

public:
    struct Level {
        double spacing = 0;
        QList<double> values;
    };

    explicit PingPlot(QWidget *parent = nullptr);

    // Кривая с подписью в легенде; повторный вызов меняет цвет.
    void setCurve(const QString &name, const QColor &color);
    void setCurveData(const QString &name, const std::deque<double> &x, const std::deque<double> &y);
    void removeCurve(const QString &name);
    void clearCurves();
    bool hasCurve(const QString &name) const;
    QStringList curveNames() const;
    QColor curveColor(const QString &name) const;

    // Диапазоны с отступом, как у вида pyqtgraph (1/√длины, от 2 до 10 %).
    void setXRange(double low, double high);
    void setYRange(double low, double high);
    double xMin() const { return m_x0; }
    double xMax() const { return m_x1; }
    double yMin() const { return m_y0; }
    double yMax() const { return m_y1; }
    void showAll();

    // Разметка оси: уровни делений (крупные, средние, мелкие) для длины в пикселях.
    static QList<Level> tickValues(double low, double high, double sizePx);
    static QString elapsedText(double seconds);
    static QStringList valueStrings(const QList<double> &values, double spacing);

protected:
    void paintEvent(QPaintEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void wheelEvent(QWheelEvent *event) override;
    void contextMenuEvent(QContextMenuEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;

private:
    struct Curve {
        QString name;
        QColor color;
        std::vector<double> x;
        std::vector<double> y;
    };

    QRectF viewRect() const;
    double padding(double lengthPx) const;
    QPointF toPixel(const QRectF &view, double x, double y) const;

    QList<Curve> m_curves;
    // Вид без отступа (задан) и с отступом (показан).
    double m_x0 = 0, m_x1 = 1;
    double m_y0 = 0, m_y1 = 1;
    double m_wantX0 = 0, m_wantX1 = 1;
    double m_wantY0 = 0, m_wantY1 = 1;
    bool m_padX = false;
    bool m_padY = false;
    // Место под подписи делений: растёт по самой длинной, сокращается с запасом 10 px.
    mutable double m_textWidth = 30;
    mutable double m_textHeight = 18;
    QPoint m_dragFrom;
    bool m_dragging = false;
};

} // namespace dno
