#include "ui/common/hostpathdelegate.h"
#include "ui/common/icons.h"

#include <QApplication>
#include <QFontMetrics>
#include <QPainter>
#include <QStyle>

namespace dno {

namespace {

constexpr int IconGap = 4;      // между значком и текстом
constexpr int SeparatorGap = 4; // по сторонам «›»

QString separator()
{
    return QStringLiteral("\u203a");
}

QString ellipsis()
{
    return QStringLiteral("\u2026");
}

int iconSize(const QStyleOptionViewItem &option)
{
    const int side = option.decorationSize.height();
    return side > 0 ? side : 16;
}

// Ширина пути: сегменты со значками и разделители; skipped - сколько первых папок свёрнуто в «…».
int trailWidth(const QFontMetrics &metrics, int icon, const QStringList &trail, int skipped)
{
    const int sep = metrics.horizontalAdvance(separator()) + 2 * SeparatorGap;
    int width = 0;
    int pieces = 0;
    if (skipped > 0) {
        width += metrics.horizontalAdvance(ellipsis());
        ++pieces;
    }
    for (int i = skipped; i < trail.size(); ++i) {
        width += icon + IconGap + metrics.horizontalAdvance(trail.at(i));
        ++pieces;
    }
    return width + qMax(0, pieces - 1) * sep;
}

int margin(const QStyleOptionViewItem &option)
{
    const QStyle *style = option.widget ? option.widget->style() : QApplication::style();
    return style->pixelMetric(QStyle::PM_FocusFrameHMargin, nullptr, option.widget) + 1;
}

} // namespace

HostPathDelegate::HostPathDelegate(int role, QObject *parent)
    : QStyledItemDelegate(parent)
    , m_role(role)
{
}

void HostPathDelegate::paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const
{
    const QStringList trail = index.data(m_role).toStringList();
    if (trail.isEmpty()) {
        QStyledItemDelegate::paint(painter, option, index);
        return;
    }
    QStyleOptionViewItem opt(option);
    initStyleOption(&opt, index);
    const QWidget *widget = opt.widget;
    QStyle *style = widget ? widget->style() : QApplication::style();
    // Фон, выделение и рамка фокуса - стилем, без текста и значка.
    opt.text.clear();
    opt.icon = QIcon();
    opt.features &= ~QStyleOptionViewItem::HasDecoration;
    style->drawControl(QStyle::CE_ItemViewItem, &opt, painter, widget);

    const QFontMetrics metrics(opt.font);
    const int icon = iconSize(opt);
    const QRect area = opt.rect.adjusted(margin(opt), 0, -margin(opt), 0);
    // Сворачиваются первые папки, пока путь не поместится; хост остаётся всегда.
    int skipped = 0;
    while (skipped < trail.size() - 1 && trailWidth(metrics, icon, trail, skipped) > area.width())
        ++skipped;
    // Не помещается и одно имя хоста - без «…», только хост с сокращённым именем.
    const bool marker = skipped > 0 && trailWidth(metrics, icon, trail, skipped) <= area.width();

    const QPalette::ColorGroup group = !(opt.state & QStyle::State_Enabled) ? QPalette::Disabled
                                       : (opt.state & QStyle::State_Active)  ? QPalette::Active
                                                                             : QPalette::Inactive;
    const bool selected = opt.state & QStyle::State_Selected;
    const QColor text = opt.palette.color(group, selected ? QPalette::HighlightedText : QPalette::Text);
    QColor dim = text;
    dim.setAlphaF(0.65);
    const QIcon::Mode mode = !(opt.state & QStyle::State_Enabled) ? QIcon::Disabled : QIcon::Normal;

    painter->save();
    painter->setFont(opt.font);
    painter->setClipRect(area);
    int x = area.left();
    const int right = area.right() + 1;
    auto drawText = [&](const QString &value, const QColor &color, int width) {
        painter->setPen(color);
        painter->drawText(QRect(x, area.top(), width, area.height()), Qt::AlignLeft | Qt::AlignVCenter, value);
        x += width;
    };
    auto drawSeparator = [&] {
        x += SeparatorGap;
        drawText(separator(), dim, metrics.horizontalAdvance(separator()));
        x += SeparatorGap;
    };
    if (marker)
        drawText(ellipsis(), dim, metrics.horizontalAdvance(ellipsis()));
    for (int i = skipped; i < trail.size() && x < right; ++i) {
        if (i > skipped || marker)
            drawSeparator();
        const bool host = i == trail.size() - 1;
        const QIcon glyph = icons::icon(host ? QStringLiteral("default") : QStringLiteral("folder"));
        glyph.paint(painter, QRect(x, area.top() + (area.height() - icon) / 2, icon, icon), Qt::AlignCenter, mode);
        x += icon + IconGap;
        QString name = trail.at(i);
        int width = metrics.horizontalAdvance(name);
        if (x + width > right) {
            name = metrics.elidedText(name, Qt::ElideRight, qMax(0, right - x));
            width = metrics.horizontalAdvance(name);
        }
        drawText(name, host ? text : dim, width);
    }
    painter->restore();
}

QSize HostPathDelegate::sizeHint(const QStyleOptionViewItem &option, const QModelIndex &index) const
{
    QSize size = QStyledItemDelegate::sizeHint(option, index);
    const QStringList trail = index.data(m_role).toStringList();
    if (trail.isEmpty())
        return size;
    QStyleOptionViewItem opt(option);
    initStyleOption(&opt, index);
    const int icon = iconSize(opt);
    size.setWidth(trailWidth(QFontMetrics(opt.font), icon, trail, 0) + 2 * margin(opt));
    size.setHeight(qMax(size.height(), icon + 2));
    return size;
}

} // namespace dno
