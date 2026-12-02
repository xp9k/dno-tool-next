#pragma once

#include "ui/commands/commandoutput.h"

#include <QDialog>
#include <QFont>
#include <QPointer>
#include <QTextCharFormat>
#include <QTimer>

class QCheckBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QTextEdit;
class QWidget;

namespace dno {

class JobController;

// Окно результата команды на хосте: живой вывод, ввод для интерактивных команд,
// перенос строк.
class CommandResultDialog : public QDialog
{
    Q_OBJECT

public:
    // jobs - источник живого вывода; пусто или завершённая команда - только просмотр.
    CommandResultDialog(const QString &hostname, const QString &output, const QString &status,
                        JobController *jobs, const QString &iid, QWidget *parent = nullptr);

    QTextEdit *textEdit() const { return m_text; }
    QLabel *statusLabel() const { return m_statusLabel; }
    QLineEdit *inputEdit() const { return m_input; }
    QWidget *inputContainer() const { return m_inputContainer; }
    QCheckBox *wrapCheckBox() const { return m_wrap; }
    QCheckBox *scrollCheckBox() const { return m_scroll; }

    void updateOutput(const QString &iid, const QString &chunk);
    void setInputWaitChanged(const QString &iid, bool waiting);
    void resultReady(const QString &iid, bool success, const QString &output);

    static QString limitForDisplay(const QString &text);

private:
    void flushPendingOutput();
    void renderOutput();
    void renderFinalOutput();
    void replaceDocument(const QString &text);
    void replaceDocumentTail(int offset, const QString &text);
    void onSendInput();
    void applyWrap(bool enabled);
    void onWrapToggled(bool enabled);
    void moveCursorToEnd();
    void setInputVisible(bool visible);
    void closeUpdates();

    QString m_iid;
    QPointer<JobController> m_jobs;
    bool m_terminal = false;
    bool m_updatesClosed = false;
    bool m_wrapLines = false;
    QFont m_font;
    QTextCharFormat m_format;
    CommandOutputText m_output;
    QString m_renderedTail;
    QStringList m_pending;
    QTimer m_renderTimer;
    QLabel *m_statusLabel = nullptr;
    QTextEdit *m_text = nullptr;
    QLineEdit *m_input = nullptr;
    QPushButton *m_send = nullptr;
    QWidget *m_inputContainer = nullptr;
    QCheckBox *m_scroll = nullptr;
    QCheckBox *m_wrap = nullptr;
};

} // namespace dno
