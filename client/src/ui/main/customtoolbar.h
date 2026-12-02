#pragma once

#include "ui/main/toolbars.h"

#include <QDialog>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QList>

#include <functional>
#include <optional>
#include <utility>

class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QListWidget;
class QPushButton;
class QSpinBox;
class QToolButton;
class QTreeWidget;
class QTreeWidgetItem;

namespace dno {

class CoreConnection;

// Пользовательские панели (custom_toolbar в settings.json).
struct CustomToolbarButton {
    QString iid;
    QString name;
    QString taskIid;
    QString icon;  // theme:<ключ> | pack:<файл> | color:<файл> | file:<путь>
};

struct CustomToolbarPanel {
    QString iid;
    QString name;
    QList<CustomToolbarButton> buttons;
    int iconSize = 32;
    bool showName = true;
};

inline constexpr int PanelIconSizeDefault = 32;
inline constexpr int PanelIconSizeMin = 16;
inline constexpr int PanelIconSizeMax = 64;

// Размер иконок в допустимых границах, иначе по умолчанию.
int sanitizePanelIconSize(int value);
QList<CustomToolbarPanel> panelsFromJson(const QJsonArray &array);
QJsonArray panelsToJson(const QList<CustomToolbarPanel> &panels);

// Поиск задачи по iid: (есть ли, имя). Задачу берёт главное окно из commands.json.
using TaskResolver = std::function<std::pair<bool, QString>(const QString &taskIid)>;

// Одна панель: название и кнопки задач.
class CustomCommandToolbar : public BaseToolbar
{
    Q_OBJECT

public:
    explicit CustomCommandToolbar(const QString &panelIid, QWidget *parent = nullptr);

    QString panelIid() const { return m_panelIid; }
    int setPanelIconSize(int size);
    void rebuild(const CustomToolbarPanel &panel, const TaskResolver &resolver);
    void refreshIcons(const CustomToolbarPanel &panel);
    QLabel *nameLabel() const { return m_nameLabel; }

signals:
    void commandRequested(const QString &taskIid);

private:
    QString m_panelIid;
    QLabel *m_nameLabel = nullptr;
    QAction *m_nameAction = nullptr;
};

// Выбор задачи для кнопки панели: дерево с поиском (CommandPickerDialog).
class CommandPickerDialog : public QDialog
{
    Q_OBJECT

public:
    explicit CommandPickerDialog(const QJsonArray &commands, QWidget *parent = nullptr);
    std::optional<QJsonObject> selected() const { return m_selected; }
    QLineEdit *searchEdit() const { return m_search; }
    QTreeWidget *tree() const { return m_tree; }

    void accept() override;

private:
    void populate(QTreeWidgetItem *parent, const QJsonArray &items);
    void applyFilter(const QString &text);

    QLineEdit *m_search;
    QTreeWidget *m_tree;
    QHash<QString, QJsonObject> m_tasks;
    std::optional<QJsonObject> m_selected;
};

// Выбор иконки: пак, цветной пак, тема, свои (IconPickerDialog).
class IconPickerDialog : public QDialog
{
    Q_OBJECT

public:
    explicit IconPickerDialog(const QString &currentSpec, QWidget *parent = nullptr);
    QString resultSpec() const { return m_resultSpec; }
    QComboBox *sourceCombo() const { return m_source; }
    QListWidget *list() const { return m_list; }
    QLineEdit *searchEdit() const { return m_search; }

    void accept() override;

private:
    QStringList currentNames() const;
    QString specFor(const QString &name) const;
    void applyFilter(const QString &text);
    void preview();
    void pickFile();

    QString m_resultSpec;
    QComboBox *m_source;
    QLineEdit *m_search;
    QListWidget *m_list;
    QLabel *m_preview;
    QLabel *m_specLabel;
    QStringList m_themeKeys;
    QStringList m_packNames;
    QStringList m_colorNames;
};

// Редактор панелей (CustomToolbarsDialog). «Применить» и «ОК» записывают панели в ядро.
class CustomToolbarsDialog : public QDialog
{
    Q_OBJECT

public:
    CustomToolbarsDialog(CoreConnection *connection, const QList<CustomToolbarPanel> &panels,
                         std::function<QJsonArray()> commands, TaskResolver resolver, QWidget *parent = nullptr);

    QList<CustomToolbarPanel> panels() const { return m_panels; }
    QListWidget *panelList() const { return m_panelList; }
    QListWidget *buttonList() const { return m_buttonList; }
    QLineEdit *nameEdit() const { return m_nameEdit; }
    QLabel *commandLabel() const { return m_cmdLabel; }
    QSpinBox *iconSizeSpin() const { return m_iconSize; }
    QCheckBox *showNameCheck() const { return m_showName; }
    QPushButton *applyButton() const { return m_applyButton; }
    QPushButton *okButton() const { return m_okButton; }

    // Для тестов: добавить панель и кнопку без окон ввода.
    void addPanelNamed(const QString &name);
    void addButtonForTask(const QJsonObject &task);
    void setButtonIcon(const QString &spec);

signals:
    // Панели записаны в ядро (после «Применить» и «ОК»).
    void applied(const QList<CustomToolbarPanel> &panels);

private:
    void refreshPanels();
    void onPanelSelected();
    void syncPanelSizeBox();
    void syncPanelShowName();
    void addPanel();
    void renamePanel();
    void deletePanel();
    QList<CustomToolbarButton> *currentButtons();
    void refreshButtons();
    void onButtonSelected();
    void refreshForm();
    void onNameEdited(const QString &text);
    void addButton();
    void deleteButton();
    void moveButton(int delta);
    void pickCommand();
    void pickIcon();
    void apply(bool closeAfter);

    CoreConnection *m_connection;
    QList<CustomToolbarPanel> m_panels;
    std::function<QJsonArray()> m_commands;
    TaskResolver m_resolver;
    int m_curPanel = 0;
    int m_curButton = 0;
    QListWidget *m_panelList;
    QListWidget *m_buttonList;
    QSpinBox *m_iconSize;
    QCheckBox *m_showName;
    QLineEdit *m_nameEdit;
    QLabel *m_cmdLabel;
    QPushButton *m_cmdButton;
    QLabel *m_iconPreview;
    QLabel *m_iconLabel;
    QPushButton *m_iconButton;
    QPushButton *m_applyButton;
    QPushButton *m_okButton;
    QPushButton *m_cancelButton;
};

} // namespace dno
