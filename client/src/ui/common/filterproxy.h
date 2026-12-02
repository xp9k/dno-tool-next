#pragma once

// Совместимость с разными версиями Qt: клиент собирается под Qt системы (МОС 12 - 6.6, МОС 13 - 6.11,
// Windows - 6.12), а API смены фильтра прокси-модели менялся. Версионные проверки Qt для виджетов и
// моделей собраны здесь и в qtcompat.h, чтобы остальной код их не содержал.

#include "ui/common/qtcompat.h"

#include <QSortFilterProxyModel>

namespace dno {

// Прокси-модель с единым способом сменить условие фильтра. До Qt 6.10 достаточно invalidateFilter(),
// с 6.10 это deprecated-путь: пара beginFilterChange/endFilterChange сообщает вид изменения точнее.
class FilterProxyModel : public QSortFilterProxyModel
{
public:
    using QSortFilterProxyModel::QSortFilterProxyModel;

protected:
    // change меняет поля, от которых зависит filterAcceptsRow.
    template <typename Change>
    void changeFilter(Change &&change)
    {
#if QT_VERSION >= QT_VERSION_CHECK(6, 10, 0)
        beginFilterChange();
        change();
        endFilterChange(QSortFilterProxyModel::Direction::Rows);
#else
        change();
        invalidateFilter();
#endif
    }
};

} // namespace dno
