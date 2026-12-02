#pragma once

#include <QDialog>
#include <QJsonObject>
#include <QJsonValue>
#include <QStringList>

#include <optional>

class QCheckBox;
class QComboBox;
class QDialogButtonBox;
class QLabel;
class QLineEdit;
class QListWidget;
class QListWidgetItem;
class QMenuBar;
class QPushButton;
class QTextEdit;

namespace dno {

class ScriptEditor;
class ShellCodeEditor;

// JSON в записи json.dumps(..., ensure_ascii=False) Python: разделители «, » и «: », ключи
// по алфавиту (так они лежат в commands.json). Так записывается текст экспорта base64.
QString pythonJsonDumps(const QJsonValue &value);

// Редактор Bash-шага. Флажки режимов
// видны только для SSH-шага (background и desktopSession заданы).
class BashEditorDialog : public QDialog
{
    Q_OBJECT

public:
    BashEditorDialog(QWidget *parent, const QString &initialText, const QStringList &customParams,
                     std::optional<bool> background = std::nullopt, std::optional<bool> desktopSession = std::nullopt);
    QString text() const;
    bool background() const;
    bool desktopSession() const;
    ShellCodeEditor *editor() const;
    QCheckBox *backgroundCheck() const { return m_background; }
    QCheckBox *desktopSessionCheck() const { return m_desktop; }

private:
    void insertParam(const QString &param);

    QStringList m_customParams;
    QMenuBar *m_menuBar;
    ScriptEditor *m_scriptEditor;
    QCheckBox *m_desktop;
    QCheckBox *m_background;
};

// Редактор SFTP-шага.
class SftpCommandEditorDialog : public QDialog
{
    Q_OBJECT

public:
    SftpCommandEditorDialog(QWidget *parent, const QString &initialText = QStringLiteral("sftp  "),
                            const QStringList &customParams = {});
    QString text() const;
    QComboBox *directionCombo() const { return m_direction; }
    QTextEdit *fromEdit() const { return m_from; }
    QTextEdit *toEdit() const { return m_to; }
    QPushButton *okButton() const;

private:
    QPushButton *parameterButton(QTextEdit *editor);
    void browseFile(QTextEdit *editor);
    void updateBrowseButtons();
    void commandChanged();
    void setHomeUpload(int number);

    QStringList m_customParams;
    QComboBox *m_direction;
    QTextEdit *m_from;
    QTextEdit *m_to;
    QPushButton *m_browseFrom;
    QPushButton *m_browseTo;
    QDialogButtonBox *m_buttons;
};

// Название и тип параметра задачи.
class ParameterEditDialog : public QDialog
{
    Q_OBJECT

public:
    explicit ParameterEditDialog(const QString &value = {}, QWidget *parent = nullptr);
    // «Имя» или «file:Имя».
    QString value() const;
    QLineEdit *nameEdit() const { return m_name; }
    QComboBox *typeCombo() const { return m_type; }

private:
    QLineEdit *m_name;
    QComboBox *m_type;
};

// Список параметров задачи.
class ParamsInputDialog : public QDialog
{
    Q_OBJECT

public:
    explicit ParamsInputDialog(const QStringList &params, QWidget *parent = nullptr);
    QStringList params() const;
    QListWidget *list() const { return m_list; }
    // Для тестов: добавить параметр без окна.
    void appendParam(const QString &value);

private:
    static void setItemValue(QListWidgetItem *item, const QString &value);
    void addParam();
    void editParam();
    void removeParam();

    QListWidget *m_list;
};

// Экспорт шагов или задачи текстом base64.
class ExportCommandDialog : public QDialog
{
    Q_OBJECT

public:
    ExportCommandDialog(QWidget *parent, const QJsonValue &commands);
    QString encodedText() const { return m_encoded; }
    QTextEdit *textEdit() const { return m_text; }

private:
    QString m_encoded;
    QTextEdit *m_text;
};

// Импорт шагов или задачи из base64.
class ImportCommandDialog : public QDialog
{
    Q_OBJECT

public:
    struct Decoded {
        bool isFullCommand = false;
        QJsonValue data;
        QString error;
    };

    explicit ImportCommandDialog(QWidget *parent = nullptr);
    Decoded decodedCommand() const;
    QTextEdit *textEdit() const { return m_text; }

private:
    QTextEdit *m_text;
};

} // namespace dno
