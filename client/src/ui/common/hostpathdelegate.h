#pragma once

#include <QStyledItemDelegate>

namespace dno {

// Путь хоста по дереву значками: папки сверху вниз, затем хост, между ними «›».
// Сегменты - QStringList в роли role (последний - имя хоста); без неё ячейка рисуется как обычно.
// Если путь не помещается, первые папки сворачиваются в «…», затем сокращается имя хоста.
class HostPathDelegate : public QStyledItemDelegate
{
public:
    explicit HostPathDelegate(int role, QObject *parent = nullptr);

    void paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const override;
    QSize sizeHint(const QStyleOptionViewItem &option, const QModelIndex &index) const override;

private:
    int m_role;
};

} // namespace dno
