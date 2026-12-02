#include "ui/settings/configwidgets.h"

#include <QCheckBox>
#include <QHBoxLayout>
#include <QHash>
#include <QLabel>
#include <QMouseEvent>
#include <QPainter>
#include <QSignalBlocker>
#include <QSlider>
#include <QVBoxLayout>

#include <cmath>

namespace dno {

// --- ThreadCountSlider ---------------------------------------------------------------

const QList<int> &ThreadCountSlider::steps()
{
    static const QList<int> values{1, 2, 4, 8, 16, 32, 64};  // THREAD_COUNT_STEPS
    return values;
}

ThreadCountSlider::ThreadCountSlider(int value, QWidget *parent) : QWidget(parent), m_value(value)
{
    m_slider = new QSlider(Qt::Horizontal, this);
    m_maxIndex = static_cast<int>(steps().size()) - 1;
    m_slider->setRange(0, m_maxIndex);
    m_slider->setSingleStep(1);
    m_slider->setPageStep(1);
    m_slider->setTickPosition(QSlider::TicksBelow);
    m_slider->setMinimumWidth(100);
    m_label = new QLabel(this);
    m_label->setMinimumWidth(qMax(28, fontMetrics().horizontalAdvance(QString::number(steps().last())) + 4));
    m_label->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    auto *layout = new QHBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->addWidget(m_slider, 1);
    layout->addWidget(m_label);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    setFocusProxy(m_slider);
    connect(m_slider, &QSlider::valueChanged, this, [this](int position) { setValue(steps().at(position)); });
    sync();
}

void ThreadCountSlider::sync()
{
    int nearest = 0;
    for (int i = 1; i <= m_maxIndex; ++i) {
        if (std::abs(steps().at(i) - m_value) < std::abs(steps().at(nearest) - m_value))
            nearest = i;
    }
    const QSignalBlocker blocker(m_slider);
    m_slider->setValue(nearest);
    m_label->setNum(m_value);
}

void ThreadCountSlider::setMaxValue(int maximum)
{
    int index = 0;
    for (int i = 0; i < steps().size(); ++i)
        if (steps().at(i) <= maximum)
            index = i;
    m_maxIndex = index;
    {
        const QSignalBlocker blocker(m_slider);
        m_slider->setRange(0, m_maxIndex);
    }
    sync();
}

void ThreadCountSlider::setValue(int value)
{
    const bool changed = value != m_value;
    m_value = value;
    sync();
    if (changed)
        emit valueChanged(value);
}

// --- OrderedCheckList -------------------------------------------------------------------

namespace {

constexpr int HandleSize = 16;

QPixmap handlePixmap(const QColor &color, qreal dpr)
{
    // «⠿»: две колонки по три точки цветом текста палитры.
    QPixmap pixmap(QSize(HandleSize, HandleSize) * dpr);
    pixmap.setDevicePixelRatio(dpr);
    pixmap.fill(Qt::transparent);
    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(Qt::NoPen);
    painter.setBrush(color);
    const qreal radius = HandleSize / 12.0;
    for (qreal column : {HandleSize * 0.36, HandleSize * 0.64})
        for (qreal row : {HandleSize * 0.25, HandleSize * 0.5, HandleSize * 0.75})
            painter.drawEllipse(QPointF(column, row), radius, radius);
    return pixmap;
}

class Handle : public QLabel
{
public:
    Handle(OrderedCheckList *owner, QWidget *row) : QLabel(row), m_owner(owner), m_row(row)
    {
        setCursor(Qt::OpenHandCursor);
        setToolTip(QStringLiteral("Перетащите, чтобы изменить порядок"));
        setPixmap(handlePixmap(palette().color(QPalette::WindowText), devicePixelRatioF()));
        setFixedWidth(HandleSize + 2);
    }

protected:
    void mousePressEvent(QMouseEvent *event) override
    {
        if (event->button() == Qt::LeftButton) {
            setCursor(Qt::ClosedHandCursor);
            m_owner->beginDrag(m_row);
            event->accept();
            return;
        }
        QLabel::mousePressEvent(event);
    }
    void mouseMoveEvent(QMouseEvent *event) override
    {
        if (event->buttons() & Qt::LeftButton) {
            m_owner->dragTo(m_owner->mapFromGlobal(event->globalPosition().toPoint()).y());
            event->accept();
            return;
        }
        QLabel::mouseMoveEvent(event);
    }
    void mouseReleaseEvent(QMouseEvent *event) override
    {
        if (event->button() == Qt::LeftButton) {
            setCursor(Qt::OpenHandCursor);
            m_owner->endDrag();
            event->accept();
            return;
        }
        QLabel::mouseReleaseEvent(event);
    }

private:
    OrderedCheckList *m_owner;
    QWidget *m_row;
};

} // namespace

OrderedCheckList::OrderedCheckList(QWidget *parent) : QWidget(parent)
{
    m_layout = new QVBoxLayout(this);
    m_layout->setContentsMargins(0, 0, 0, 0);
    m_layout->setSpacing(2);
}

void OrderedCheckList::setRows(const QList<Row> &rows, const QHash<QString, QString> &tooltips)
{
    for (const RowWidgets &row : std::as_const(m_rows)) {
        m_layout->removeWidget(row.row);
        row.row->deleteLater();
    }
    m_rows.clear();
    for (const Row &data : rows) {
        auto *row = new QWidget(this);
        auto *layout = new QHBoxLayout(row);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->setSpacing(4);
        layout->addWidget(new Handle(this, row));
        auto *check = new QCheckBox(data.label, row);
        check->setChecked(data.checked);
        if (tooltips.contains(data.key))
            check->setToolTip(tooltips.value(data.key));
        connect(check, &QCheckBox::toggled, this, &OrderedCheckList::itemChanged);
        layout->addWidget(check);
        layout->addStretch(1);
        m_rows.append({data.key, row, check});
        m_layout->addWidget(row);
    }
}

int OrderedCheckList::indexOf(const QString &key) const
{
    for (int i = 0; i < m_rows.size(); ++i)
        if (m_rows.at(i).key == key)
            return i;
    return -1;
}

QStringList OrderedCheckList::order() const
{
    QStringList keys;
    for (const RowWidgets &row : m_rows)
        keys.append(row.key);
    return keys;
}

QStringList OrderedCheckList::checked() const
{
    QStringList keys;
    for (const RowWidgets &row : m_rows)
        if (row.check->isChecked())
            keys.append(row.key);
    return keys;
}

bool OrderedCheckList::isChecked(const QString &key) const
{
    const int index = indexOf(key);
    return index >= 0 && m_rows.at(index).check->isChecked();
}

void OrderedCheckList::setCheckable(const QString &key, bool enabled)
{
    const int index = indexOf(key);
    if (index >= 0)
        m_rows.at(index).check->setEnabled(enabled);
}

QCheckBox *OrderedCheckList::checkBox(const QString &key) const
{
    const int index = indexOf(key);
    return index >= 0 ? m_rows.at(index).check : nullptr;
}

void OrderedCheckList::setRowWidget(const QString &key, QWidget *widget)
{
    const int index = indexOf(key);
    if (index < 0)
        return;
    QWidget *row = m_rows.at(index).row;
    widget->setParent(row);
    static_cast<QHBoxLayout *>(row->layout())->insertWidget(2, widget);
    widget->show();
}

void OrderedCheckList::moveRow(const QString &key, int index)
{
    const int current = indexOf(key);
    if (current < 0)
        return;
    index = qBound(0, index, static_cast<int>(m_rows.size()) - 1);
    if (current == index)
        return;
    const RowWidgets row = m_rows.takeAt(current);
    m_rows.insert(index, row);
    m_layout->removeWidget(row.row);
    m_layout->insertWidget(index, row.row);
    emit itemChanged();
}

void OrderedCheckList::beginDrag(QWidget *row)
{
    m_dragging = row;
}

void OrderedCheckList::dragTo(int y)
{
    // Строка встаёт туда, где курсор прошёл середину соседней строки.
    if (!m_dragging)
        return;
    int current = -1;
    for (int i = 0; i < m_rows.size(); ++i)
        if (m_rows.at(i).row == m_dragging)
            current = i;
    if (current < 0)
        return;
    int target = current;
    for (int i = 0; i < m_rows.size(); ++i) {
        if (i == current)
            continue;
        const int middle = m_rows.at(i).row->geometry().center().y();
        if (i < current && y < middle)
            target = qMin(target, i);
        else if (i > current && y > middle)
            target = qMax(target, i);
    }
    moveRow(m_rows.at(current).key, target);
}

void OrderedCheckList::endDrag()
{
    m_dragging = nullptr;
}

} // namespace dno
