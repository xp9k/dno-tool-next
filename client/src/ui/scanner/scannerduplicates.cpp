#include "ui/scanner/scannerduplicates.h"

#include <QDialogButtonBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QPushButton>
#include <QTreeWidget>
#include <QVBoxLayout>

namespace dno {

ScannerDuplicatesDialog::ScannerDuplicatesDialog(const QList<ScannerDuplicate> &duplicates, int newCount,
                                                 const QString &targetFolder, QWidget *parent)
    : QDialog(parent), m_newCount(newCount)
{
    setWindowTitle(QStringLiteral("Сканирование - хосты уже существуют"));
    resize(800, 460);
    setSizeGripEnabled(true);
    auto *layout = new QVBoxLayout(this);
    auto *label = new QLabel(QStringLiteral("Новых хостов: %1. Уже существуют: %2.\n"
                                            "Совпадения определяются по адресу и SSH-порту во всём локальном дереве.\n"
                                            "Отметьте хосты, которые нужно добавить повторно. "
                                            "Неотмеченные дубликаты будут пропущены.")
                                 .arg(newCount)
                                 .arg(duplicates.size()));
    label->setWordWrap(true);
    layout->addWidget(label);
    auto *target = new QLabel(QStringLiteral("Папка назначения: %1").arg(targetFolder));
    target->setTextFormat(Qt::PlainText);
    target->setWordWrap(true);
    layout->addWidget(target);

    m_tree = new QTreeWidget(this);
    m_tree->setHeaderLabels(
        {QStringLiteral("Добавить повторно"), QStringLiteral("Адрес : SSH-порт"), QStringLiteral("Уже находится в папках")});
    m_tree->setRootIsDecorated(false);
    m_tree->setAlternatingRowColors(true);
    for (const ScannerDuplicate &duplicate : duplicates) {
        auto *item = new QTreeWidgetItem({duplicate.name, duplicate.address, duplicate.locations});
        item->setData(0, Qt::UserRole, duplicate.index);
        item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
        item->setCheckState(0, Qt::Unchecked);
        item->setToolTip(2, duplicate.locations);
        m_tree->addTopLevelItem(item);
    }
    m_tree->header()->setSectionResizeMode(QHeaderView::Interactive);
    m_tree->setColumnWidth(0, 220);
    m_tree->setColumnWidth(1, 180);
    layout->addWidget(m_tree);

    auto *actions = new QHBoxLayout;
    auto *selectAll = new QPushButton(QStringLiteral("Отметить все"));
    connect(selectAll, &QPushButton::clicked, this, [this] { markAll(Qt::Checked); });
    auto *clearAll = new QPushButton(QStringLiteral("Снять все"));
    connect(clearAll, &QPushButton::clicked, this, [this] { markAll(Qt::Unchecked); });
    actions->addWidget(selectAll);
    actions->addWidget(clearAll);
    actions->addStretch();
    layout->addLayout(actions);

    m_buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    m_buttons->button(QDialogButtonBox::Cancel)->setText(QStringLiteral("Отмена импорта"));
    connect(m_buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(m_buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    layout->addWidget(m_buttons);
    connect(m_tree, &QTreeWidget::itemChanged, this, &ScannerDuplicatesDialog::updateCount);
    updateCount();
}

QSet<int> ScannerDuplicatesDialog::selectedIndices() const
{
    QSet<int> out;
    for (int row = 0; row < m_tree->topLevelItemCount(); ++row) {
        const QTreeWidgetItem *item = m_tree->topLevelItem(row);
        if (item->checkState(0) == Qt::Checked)
            out.insert(item->data(0, Qt::UserRole).toInt());
    }
    return out;
}

void ScannerDuplicatesDialog::markAll(Qt::CheckState state)
{
    {
        const QSignalBlocker blocker(m_tree);
        for (int row = 0; row < m_tree->topLevelItemCount(); ++row)
            m_tree->topLevelItem(row)->setCheckState(0, state);
    }
    updateCount();
}

void ScannerDuplicatesDialog::updateCount()
{
    const int count = m_newCount + static_cast<int>(selectedIndices().size());
    m_buttons->button(QDialogButtonBox::Ok)
        ->setText(count ? QStringLiteral("Добавить · %1").arg(count) : QStringLiteral("Пропустить все"));
}

} // namespace dno
