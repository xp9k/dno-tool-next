#pragma once

#include <QDialog>
#include <QList>
#include <QSet>

class QDialogButtonBox;
class QTreeWidget;

namespace dno {

// Хост импорта, который уже есть в дереве.
struct ScannerDuplicate {
    int index;         // номер в списке импорта
    QString name;
    QString address;   // «адрес : SSH-порт»
    QString locations; // папки, где он уже есть
};

// Выбор повторно добавляемых хостов при импорте из сканера: возвращает номера
// отмеченных копий, неотмеченные пропускаются.
class ScannerDuplicatesDialog : public QDialog
{
    Q_OBJECT

public:
    ScannerDuplicatesDialog(const QList<ScannerDuplicate> &duplicates, int newCount, const QString &targetFolder,
                            QWidget *parent = nullptr);

    QSet<int> selectedIndices() const;
    QTreeWidget *tree() const { return m_tree; }
    QDialogButtonBox *buttons() const { return m_buttons; }

private:
    void markAll(Qt::CheckState state);
    void updateCount();

    QTreeWidget *m_tree;
    QDialogButtonBox *m_buttons;
    int m_newCount;
};

} // namespace dno
