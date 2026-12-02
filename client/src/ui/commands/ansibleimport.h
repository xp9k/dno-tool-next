#pragma once

#include <QDialog>
#include <QJsonArray>
#include <QJsonObject>
#include <QStringList>

class QCheckBox;
class QComboBox;
class QGroupBox;
class QLabel;
class QLineEdit;
class QMimeData;
class QPushButton;
class QSplitter;
class QTabWidget;
class QTimer;
class QTreeWidget;
class QTreeWidgetItem;

namespace dno {

class CoreConnection;
class ScriptEditor;
class ShellCodeEditor;

// Настройки преобразования (ImportOptions в core/commands/ansible_import.py).
struct AnsibleOptions {
    QString privileges = QStringLiteral("playbook");  // playbook|sudo|su|none
    bool softenErrors = true;
    QString whenMode = QStringLiteral("inline");  // inline|comment
    bool singleTask = true;
    bool hostFacts = true;
    bool comments = true;
    bool handlers = true;
    QString unknownModules = QStringLiteral("skip");  // skip|todo
    QString stageDir = QStringLiteral("/tmp");
    QString registerMode = QStringLiteral("comment");  // comment|fusion|session
    bool normalizeDnf4 = true;

    // Санитизированная копия (защита от мусора из настроек).
    AnsibleOptions normalized() const;
    QJsonObject toJson() const;
};

// Вставка Ansible YAML, проверка и импорт как задач. Разбор - в ядре (POST /commands/ansible-parse),
// при вводе с задержкой 500 мс, одновременно не больше одного запроса.
class AnsibleImportDialog : public QDialog
{
    Q_OBJECT

public:
    static constexpr int MaxYamlChars = 1'000'000;

    AnsibleImportDialog(CoreConnection *connection, QWidget *parent = nullptr);

    // Задачи для редактора без служебных полей ansible_*.
    QJsonArray tasks() const;
    QStringList warnings() const;
    QJsonObject result() const { return m_result; }

    ShellCodeEditor *input() const { return m_input; }
    ShellCodeEditor *detail() const { return m_detail; }
    ShellCodeEditor *dump() const { return m_dump; }
    QLabel *summaryLabel() const { return m_summary; }
    QLabel *detailTitle() const { return m_detailTitle; }
    QTreeWidget *preview() const { return m_preview; }
    QPushButton *importButton() const { return m_importButton; }
    QComboBox *privilegesCombo() const { return m_privileges; }
    QComboBox *registerCombo() const { return m_registerMode; }
    QCheckBox *singleTaskCheck() const { return m_singleTask; }
    QLineEdit *stageDirEdit() const { return m_stageDir; }
    // Разбор последнего текста завершён (для тестов).
    bool isParsed() const { return m_parsedRevision == m_revision; }
    // Каталог локальных файлов (copy src и т. п.): папка перетащенного .yml, иначе текущая.
    QString baseDir() const;
    // Как перетаскивание .yml: текст файла в поле и его каталог для локальных src.
    bool loadYamlFile(const QString &path);

    void accept() override;
    void reject() override;

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    void setupOptionsPanel();
    void restoreGeometryState();
    void saveGeometryState();
    AnsibleOptions loadOptions() const;
    void saveOptions();
    void applyOptions(const AnsibleOptions &options);
    AnsibleOptions options() const;
    void optionChanged();
    static QString optionsSummary(const AnsibleOptions &options);
    void refreshComboTip(QComboBox *combo);
    void scheduleCheck();
    void check();
    void parseFinished(int revision, const QJsonObject &result);
    void stopParse();
    void importClicked();
    void showPreviewItem(QTreeWidgetItem *current);
    QString fullResultText() const;
    QTreeWidgetItem *previewEntry(QTreeWidgetItem *parent, const QString &kind, const QString &caption,
                                  const QString &text, const QString &details = {}, bool shell = false);
    void renderPreview();

    CoreConnection *m_connection;
    QString m_droppedDir;
    int m_revision = 0;
    int m_parsedRevision = -1;
    int m_parseRevision = -1;
    bool m_parseInFlight = false;
    bool m_parsePending = false;
    bool m_parseClosed = false;
    QJsonObject m_result;
    QTimer *m_checkTimer;
    QSplitter *m_splitterV;
    QSplitter *m_splitterH;
    QSplitter *m_splitterPreview;
    ScriptEditor *m_inputView;
    ShellCodeEditor *m_input;
    QGroupBox *m_optionsBox = nullptr;
    QComboBox *m_privileges = nullptr;
    QComboBox *m_whenMode = nullptr;
    QComboBox *m_unknownModules = nullptr;
    QComboBox *m_registerMode = nullptr;
    QCheckBox *m_softenErrors = nullptr;
    QCheckBox *m_singleTask = nullptr;
    QCheckBox *m_hostFacts = nullptr;
    QCheckBox *m_comments = nullptr;
    QCheckBox *m_handlers = nullptr;
    QCheckBox *m_normalizeDnf4 = nullptr;
    QLineEdit *m_stageDir = nullptr;
    QHash<QComboBox *, QString> m_comboTips;
    QLabel *m_summary;
    QTreeWidget *m_preview;
    QLabel *m_detailTitle;
    QPushButton *m_copyStep;
    ScriptEditor *m_detailView;
    ShellCodeEditor *m_detail;
    QPushButton *m_copyButton;
    ScriptEditor *m_dumpView;
    ShellCodeEditor *m_dump;
    QPushButton *m_importButton;
    QPushButton *m_cancelButton;
};

} // namespace dno
