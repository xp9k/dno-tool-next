#pragma once

#include <QList>
#include <QPair>
#include <QString>
#include <QTimer>
#include <QToolBar>

class QAction;
class QLabel;
class QMenu;
class QSlider;
class QToolButton;

namespace dno {

// Стиль тулбаров: кнопки 32x32, плоская подсветка состояний.
QString toolbarQss();

// Тулбары главного окна: высота 36, иконки
// 32x32, только иконки, плоская подсветка из ролей палитры, кнопка переполнения «три точки».
class BaseToolbar : public QToolBar
{
    Q_OBJECT

public:
    explicit BaseToolbar(QWidget *parent = nullptr);

    // Кнопка действия с подписью рядом со значком (значок - размера панели): стиль панели ограничивает
    // остальные кнопки шириной значка, этой даётся ширина подписи.
    QToolButton *addLabeledAction(QAction *action);

protected:
    QAction *addIconAction(const QString &text, const QString &iconKey, const QString &tip, bool toggle = false);
    bool event(QEvent *event) override;
    void childEvent(QChildEvent *event) override;
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    QToolButton *extButton() const;
    void refreshExtButton();
    void setExtIcon();
    void fitExtButton(QToolButton *button);

    bool m_extFiltering = false;
};

class DeviceTreeToolbar : public BaseToolbar
{
    Q_OBJECT

public:
    explicit DeviceTreeToolbar(QWidget *parent = nullptr);

    QAction *addFolder;
    QAction *addDevice;
    QAction *addRange;
    QAction *sort;
    QAction *expandAll;
    QAction *collapseAll;
    QAction *nodes;
};

class ViewToolbar : public BaseToolbar
{
    Q_OBJECT

public:
    explicit ViewToolbar(QWidget *parent = nullptr);

    int iconSize() const;
    void setIconSizeValue(int size);

    QAction *onlineOnly;
    QAction *thumbnails;
    QAction *thumbnailStyle;
    QToolButton *hostInfo;
    QMenu *hostInfoMenu;

signals:
    void iconSizeChanged(int size);

protected:
    void showEvent(QShowEvent *event) override;

private:
    QSlider *m_slider;
    QLabel *m_value;
    QTimer m_debounce;
};

// Тулбар функций (Veyon или «Управление»): группы действий через разделители.
class FeatureToolbar : public BaseToolbar
{
    Q_OBJECT

public:
    struct Feature {
        QString token;
        QString iconKey;
        QString text;
    };
    FeatureToolbar(const QList<QList<Feature>> &groups, QWidget *parent = nullptr);

    QList<QPair<QString, QAction *>> features() const { return m_features; }

signals:
    void featureTriggered(const QString &token);

private:
    QList<QPair<QString, QAction *>> m_features;
};

FeatureToolbar *createVeyonToolbar(QWidget *parent = nullptr);
FeatureToolbar *createControlToolbar(QWidget *parent = nullptr);

// Группы действий «Управление»: тулбар и подменю списка.
QList<QList<FeatureToolbar::Feature>> controlFeatureGroups();
QList<QList<FeatureToolbar::Feature>> veyonFeatureGroups();
// Подпись функции Veyon в меню (подменю «Veyon» хоста, кнопка «Veyon» окна VNC): короче, чем
// на панели, где нужно уточнение «(Veyon)».
QString veyonFeatureMenuText(const FeatureToolbar::Feature &feature);

// Поля тултипа хоста: ключ, подпись, живое ли поле.
struct TooltipField {
    QString key;
    QString label;
    bool live;
};
QList<TooltipField> tooltipMenuFields();

} // namespace dno
