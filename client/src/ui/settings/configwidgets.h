#pragma once

#include <QHash>
#include <QList>
#include <QStringList>
#include <QWidget>

class QCheckBox;
class QLabel;
class QSlider;
class QVBoxLayout;

namespace dno {

// Ползунок числа потоков: шаги 1..64
// (степени двойки), значение вне списка из старых настроек сохраняется точно, пока
// ползунок не сдвинут.
class ThreadCountSlider : public QWidget
{
    Q_OBJECT

public:
    static const QList<int> &steps();
    explicit ThreadCountSlider(int value = 1, QWidget *parent = nullptr);
    int value() const { return m_value; }
    void setValue(int value);
    QSlider *slider() const { return m_slider; }
    // Верхний предел значения (по умолчанию 64): шаги выше него недоступны (например, у камер не больше 32).
    void setMaxValue(int maximum);

signals:
    void valueChanged(int value);

private:
    void sync();
    int m_value;
    int m_maxIndex = 0;
    QSlider *m_slider;
    QLabel *m_label;
};

// Галочки в столбец, порядок меняется перетаскиванием за ручку «⠿».
class OrderedCheckList : public QWidget
{
    Q_OBJECT

public:
    struct Row {
        QString key;
        QString label;
        bool checked;
    };
    explicit OrderedCheckList(QWidget *parent = nullptr);

    void setRows(const QList<Row> &rows, const QHash<QString, QString> &tooltips = {});
    QStringList order() const;
    QStringList checked() const;
    bool isChecked(const QString &key) const;
    void setCheckable(const QString &key, bool enabled);
    void setRowWidget(const QString &key, QWidget *widget);
    void moveRow(const QString &key, int index);
    QCheckBox *checkBox(const QString &key) const;

    // Перетаскивание (вызывается ручкой строки).
    void beginDrag(QWidget *row);
    void dragTo(int y);
    void endDrag();

signals:
    void itemChanged();

private:
    struct RowWidgets {
        QString key;
        QWidget *row;
        QCheckBox *check;
    };
    int indexOf(const QString &key) const;

    QVBoxLayout *m_layout;
    QList<RowWidgets> m_rows;
    QWidget *m_dragging = nullptr;
};

} // namespace dno
