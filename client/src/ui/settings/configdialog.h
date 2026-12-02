#pragma once

#include <QDialog>
#include <QJsonObject>
#include <QTimer>
#include <QVariantMap>

class QCheckBox;
class QComboBox;
class QTabWidget;

namespace dno {

class CoreData;
class OrderedCheckList;

// Окно «Настройки» (пункт «Конфигурация»):
// вкладки Отображение и Внешний вид (клиентские настройки; настройки ядра - в окне «Настройки ядра»). Тема и иконки применяются сразу (с задержкой
// 200 мс), сохраняются только по «Сохранить», «Отмена» возвращает прежние.
class ConfigDialog : public QDialog
{
    Q_OBJECT

public:
    explicit ConfigDialog(CoreData *data, QWidget *parent = nullptr);

    // Что уходит ядру (PATCH /settings) и что остаётся у пользователя (ClientSettings).
    QVariantMap clientValues() const;
    void save();

    QTabWidget *tabs() const { return m_tabs; }
    QComboBox *themeCombo() const { return m_theme; }
    QComboBox *iconThemeCombo() const { return m_iconTheme; }
    OrderedCheckList *captionList() const { return m_captions; }
    QCheckBox *queryInfoCheck() const { return m_queryInfo; }
    QCheckBox *kaomojiCheck() const { return m_kaomoji; }

signals:
    // Тема или набор иконок применены (превью или откат): окно перечитывает иконки.
    void appearanceChanged();
    void saved();

public slots:
    void reject() override;

private:
    void setupDisplayTab(const QJsonObject &display);
    void syncQueryDependents();
    void applyPendingThemes();

    CoreData *m_data;
    QJsonObject m_initial;
    QTabWidget *m_tabs;
    QCheckBox *m_queryInfo;
    QCheckBox *m_tooltipInfo;
    OrderedCheckList *m_captions;
    QComboBox *m_userMode;
    QComboBox *m_groupOrder = nullptr;
    QCheckBox *m_expand;
    QCheckBox *m_kaomoji;
    QComboBox *m_theme;
    QComboBox *m_iconTheme;
    QTimer m_themeTimer;
    QString m_pendingTheme;
    QString m_pendingIconTheme;
    QString m_initialTheme;
    QString m_initialIconTheme;
    QString m_appliedTheme;
};

} // namespace dno
