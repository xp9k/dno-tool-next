#pragma once

#include <QPlainTextEdit>
#include <QPointer>
#include <QRegularExpression>
#include <QWidget>

#include <optional>
#include <utility>

class QAction;
class QActionGroup;
class QCheckBox;
class QLabel;
class QLineEdit;
class QMenu;
class QMenuBar;
class QPushButton;

namespace dno {

class BashSyntaxHighlighter;
class ThemedHighlighter;

// Моноширинный шрифт редакторов кода.
QFont scriptFont();

// Поле кода: номера строк, подсветка текущей строки и слова, отступы,
// действия над строками.
class ShellCodeEditor : public QPlainTextEdit
{
    Q_OBJECT

public:
    explicit ShellCodeEditor(QWidget *parent = nullptr);

    void setReadOnly(bool enabled);
    int gutterWidth() const;
    void paintLineNumbers(QPaintEvent *event);
    void indent(bool backwards);
    // duplicate, delete, up, down, comment.
    void lineAction(const QString &operation);
    void setLanguage(const QString &language);
    QString language() const { return m_language; }
    ThemedHighlighter *highlighter() const;

    int indentWidth = 4;
    bool useTabs = false;

signals:
    void readOnlyChanged();

protected:
    void resizeEvent(QResizeEvent *event) override;
    void changeEvent(QEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;
    void wheelEvent(QWheelEvent *event) override;
    void insertFromMimeData(const QMimeData *source) override;

private:
    void updateMargin();
    void updateGutter(const QRect &rect, int dy);
    void highlightCurrentLine();

    QWidget *m_gutter = nullptr;
    QPointer<ThemedHighlighter> m_highlighter;
    QString m_language = QStringLiteral("Bash");
};

// Редактор с меню «Правка», «Поиск», «Вид», «Настройки», панелью поиска и строкой
// состояния. Меню языков (кроме Bash и обычного текста) - этап D.
class ScriptEditor : public QWidget
{
    Q_OBJECT

public:
    explicit ScriptEditor(QWidget *parent = nullptr, bool readOnly = false, bool showMenu = true);

    ShellCodeEditor *editor() const { return m_editor; }
    QMenuBar *menuBar() const { return m_menuBar; }
    QMenu *actionsMenu() const { return m_actionsMenu; }
    QAction *saveAction() const { return m_save; }
    QMenu *searchMenu() const { return m_searchMenu; }
    QMenu *viewMenu() const { return m_viewMenu; }
    QMenu *settingsMenu() const { return m_settingsMenu; }
    QAction *replaceAction() const { return m_replaceAction; }
    QLineEdit *searchEdit() const { return m_search; }
    QLineEdit *replacementEdit() const { return m_replacement; }
    QCheckBox *caseCheck() const { return m_case; }
    QCheckBox *wholeCheck() const { return m_whole; }
    QCheckBox *regexCheck() const { return m_regex; }
    QLabel *searchError() const { return m_searchError; }
    QLabel *statusLabel() const { return m_status; }
    QWidget *searchPanel() const { return m_searchPanel; }

    // Перенести меню редактора в меню содержащего окна.
    void attachMenuBar(QMenuBar *menuBar);
    void setSaveEnabled(bool enabled);
    void setReadOnly(bool enabled);
    void setLanguage(const QString &language);

    void find(bool backwards = false, bool fromStart = false);
    void replaceOne();
    void replaceAll();
    void focusSearch(bool replace = false);

signals:
    void saveRequested();

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;

private:
    QAction *addEditorAction(const QString &label, const QString &shortcut, const std::function<void()> &callback,
                             bool mutating = false, QMenu *menu = nullptr, bool inMenu = true);
    void updateActions();
    void indentationChanged(int index);
    void showWhitespace(bool enabled);
    void searchChanged();
    std::optional<QRegularExpression> pattern();
    // Подстановка групп в замену, как match.expand в Python (\1, \g<имя>, \n, \t).
    std::optional<QString> expand(const QRegularExpressionMatch &match, const QString &templ);
    void gotoLine();
    void updateStatus();

    ShellCodeEditor *m_editor;
    QMenuBar *m_menuBar;
    QMenu *m_actionsMenu;
    QMenu *m_searchMenu;
    QMenu *m_viewMenu;
    QMenu *m_settingsMenu;
    QAction *m_wrap;
    QAction *m_whitespace;
    QWidget *m_searchPanel;
    QWidget *m_replacePanel;
    QLineEdit *m_search;
    QLineEdit *m_replacement;
    QCheckBox *m_case;
    QCheckBox *m_whole;
    QCheckBox *m_regex;
    QLabel *m_searchError;
    QLabel *m_status;
    QList<QPushButton *> m_replaceButtons;
    QList<QAction *> m_mutating;
    QAction *m_replaceAction = nullptr;
    QAction *m_undo = nullptr;
    QAction *m_redo = nullptr;
    QAction *m_save = nullptr;
    bool m_saveEnabled = false;
    std::optional<std::pair<int, int>> m_lastMatch;
    QActionGroup *m_languageGroup;
    QHash<QString, QAction *> m_languageActions;
    QList<QAction *> m_indentationActions;
};

} // namespace dno
