#pragma once

// Заголовок таблицы с двумя уровнями: верхняя полоса групп («SSH», «Veyon», «VNC»),
// каждая охватывает несколько колонок, и нижняя полоса обычных подзаголовков. Колонки
// вне групп рисуются на полную высоту. Группа со свёрнутостью рисуется со стрелкой,
// щелчок по ней - сигнал groupClicked; ячейка группы охватывает только видимые колонки.

#include <QHeaderView>
#include <QList>
#include <QString>

namespace dno {

class GroupedHeaderView : public QHeaderView
{
    Q_OBJECT

public:
    struct Group {
        QString key;
        QString label;
        QString tooltip;
        QList<int> columns;
        int collapsed = -1;  // -1 - без стрелки, 0 - развёрнута, 1 - свёрнута
    };

    explicit GroupedHeaderView(Qt::Orientation orientation, QWidget *parent = nullptr);

    void setGroupedHeaders(const QList<Group> &groups);
    const QList<Group> &groups() const { return m_groups; }
    int groupHeight() const;
    QRect groupRect(int index) const;
    int groupAt(const QPoint &pos) const;
    // Ширина, при которой подпись группы не обрезается.
    int groupMinimumWidth(const QString &label, bool collapsible) const;

    QSize sizeHint() const override;

signals:
    void groupClicked(int index);

protected:
    void mousePressEvent(QMouseEvent *event) override;
    void mouseDoubleClickEvent(QMouseEvent *event) override;
    bool viewportEvent(QEvent *event) override;
    QSize sectionSizeFromContents(int logicalIndex) const override;
    void paintEvent(QPaintEvent *event) override;

private:
    bool inGroup(int logical) const;
    void drawGroupCell(QPainter &painter, const QRect &rect, const Group &group) const;
    void drawSectionCell(QPainter &painter, const QRect &rect, int logical, bool fullHeight) const;

    static constexpr int GroupHeight = 22;
    static constexpr int BottomMargin = 2;
    static constexpr int ArrowSize = 9;
    QList<Group> m_groups;
};

} // namespace dno
