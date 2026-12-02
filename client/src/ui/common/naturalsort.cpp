#include "ui/common/naturalsort.h"

#include <QList>

namespace dno {

namespace {

struct Token {
    bool number;
    QString text;  // текст в нижнем регистре или число без ведущих нулей (цифры ASCII)
};

// re.split(r"(\d+)", s.lower()): токены чередуются «текст, число, текст, ...», первым и
// последним всегда идёт текст (возможно пустой), поэтому типы на одной позиции совпадают.
QList<Token> tokens(const QString &source)
{
    const QString s = source.toLower();
    QList<Token> out;
    QString text;
    int i = 0;
    while (i < s.size()) {
        if (!s.at(i).isDigit()) {
            text.append(s.at(i++));
            continue;
        }
        out.append({false, text});
        text.clear();
        QString digits;
        while (i < s.size() && s.at(i).isDigit())
            digits.append(QChar(u'0' + s.at(i++).digitValue()));
        int zeros = 0;
        while (zeros < digits.size() - 1 && digits.at(zeros) == u'0')
            ++zeros;
        out.append({true, digits.mid(zeros)});
    }
    out.append({false, text});
    return out;
}

} // namespace

int naturalCompare(const QString &a, const QString &b)
{
    const QList<Token> left = tokens(a), right = tokens(b);
    const qsizetype count = qMin(left.size(), right.size());
    for (qsizetype i = 0; i < count; ++i) {
        const Token &l = left.at(i), &r = right.at(i);
        if (l.number) {
            if (l.text.size() != r.text.size())
                return l.text.size() < r.text.size() ? -1 : 1;
        }
        // Как сравнение строк Python: по кодам символов, без учёта локали.
        if (const int c = QString::compare(l.text, r.text, Qt::CaseSensitive); c != 0)
            return c < 0 ? -1 : 1;
    }
    if (left.size() != right.size())
        return left.size() < right.size() ? -1 : 1;
    return 0;
}

} // namespace dno
