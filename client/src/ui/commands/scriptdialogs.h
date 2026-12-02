#pragma once

#include <QDialog>
#include <QJsonObject>
#include <QList>
#include <QStringList>

#include <utility>

class QTableWidget;

namespace dno {

class ScriptEditor;
class ShellCodeEditor;

// Стандартные параметры задач.
const QList<std::pair<QString, QString>> &standardParams();

// Справка по параметрам (ParamsHelpDialog).
class ParamsHelpDialog : public QDialog
{
    Q_OBJECT

public:
    explicit ParamsHelpDialog(QWidget *parent = nullptr, const QStringList &customParams = {});
    QTableWidget *table() const { return m_table; }

private:
    QTableWidget *m_table;
};

// Просмотр скрипта только для чтения: поиск и номера строк.
// «Информация о задаче» показывает в нём задачу.
class BashViewerDialog : public QDialog
{
    Q_OBJECT

public:
    explicit BashViewerDialog(QWidget *parent = nullptr, const QString &initialText = {});
    ScriptEditor *scriptEditor() const { return m_scriptEditor; }
    ShellCodeEditor *editor() const;

private:
    ScriptEditor *m_scriptEditor;
};

// Текст окна «Информация о выбранной команде».
QString taskInfoText(const QJsonObject &task, int defaultTimeout);

} // namespace dno
