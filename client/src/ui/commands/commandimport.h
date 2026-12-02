#pragma once

#include <QDialog>
#include <QJsonArray>
#include <QJsonObject>

class QCheckBox;
class QLabel;
class QListWidget;
class QRadioButton;

namespace dno {

// Выбор режима импорта задач с превью.
class CommandImportDialog : public QDialog
{
    Q_OBJECT

public:
    CommandImportDialog(const QJsonObject &previewStats, int localCount, QWidget *parent = nullptr);
    // "merge" или "replace".
    QString selectedMode() const;
    QRadioButton *mergeRadio() const { return m_merge; }
    QRadioButton *replaceRadio() const { return m_replace; }
    QLabel *previewLabel() const { return m_preview; }
    QLabel *warningLabel() const { return m_warning; }

private:
    QString previewText() const;
    void refreshWarning();

    QJsonObject m_stats;
    int m_localCount;
    QRadioButton *m_merge;
    QRadioButton *m_replace;
    QLabel *m_preview;
    QLabel *m_warning;
};

// Общее решение по конфликтам импорта.
class CommandConflictDialog : public QDialog
{
    Q_OBJECT

public:
    CommandConflictDialog(const QJsonArray &conflicts, QWidget *parent = nullptr, int maxShown = 10);
    // {"name": "mine"|"theirs", "parent": "mine"|"theirs"}.
    QJsonObject resolution() const;
    QListWidget *list() const { return m_list; }
    QRadioButton *theirsRadio() const { return m_theirs; }

private:
    QListWidget *m_list;
    QRadioButton *m_mine;
    QRadioButton *m_theirs;
    QCheckBox *m_applyAll;
};

} // namespace dno
