#pragma once

#include <QString>

namespace dno {

// Естественное сравнение строк: строка в нижнем
// регистре делится на текст и числа, числа сравниваются как числа («.2» раньше «.10»).
// Возвращает <0, 0 или >0. Сортировка дерева и порядок хостов в секциях списка.
int naturalCompare(const QString &a, const QString &b);
inline bool naturalLess(const QString &a, const QString &b)
{
    return naturalCompare(a, b) < 0;
}

} // namespace dno
