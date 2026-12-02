#include "ui/commands/commandimport.h"

#include <QButtonGroup>
#include <QCheckBox>
#include <QDialogButtonBox>
#include <QLabel>
#include <QListWidget>
#include <QPushButton>
#include <QRadioButton>
#include <QVBoxLayout>

namespace dno {

namespace {

QString formatPath(const QJsonValue &path)
{
    QStringList parts;
    for (const QJsonValue &part : path.toArray()) {
        const QString text = part.toString();
        if (!text.isEmpty())
            parts.append(text);
    }
    return parts.isEmpty() ? QStringLiteral("(корень)") : parts.join(QStringLiteral(" / "));
}

} // namespace

// --- CommandImportDialog -------------------------------------------------------------------

CommandImportDialog::CommandImportDialog(const QJsonObject &previewStats, int localCount, QWidget *parent)
    : QDialog(parent), m_stats(previewStats), m_localCount(localCount)
{
    setSizeGripEnabled(true);
    setWindowTitle(QStringLiteral("Импорт задач"));
    setMinimumWidth(420);
    auto *layout = new QVBoxLayout(this);
    auto *info = new QLabel(QStringLiteral("Выберите режим импорта. Те же задачи находятся сами, "
                                           "новые задачи добавляются в совпавшую категорию."));
    info->setWordWrap(true);
    info->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Maximum);
    layout->addWidget(info);
    m_merge = new QRadioButton(QStringLiteral("Обновить (рекомендуется)"));
    m_merge->setChecked(true);
    m_merge->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
    m_merge->setToolTip(QStringLiteral("Обновить найденные задачи на месте, добавить новые. Ничего не удаляет и не перемещает."));
    layout->addWidget(m_merge);
    m_replace = new QRadioButton(QStringLiteral("Заменить все"));
    m_replace->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
    m_replace->setToolTip(QStringLiteral("Полностью заменить текущие задачи содержимым файла."));
    layout->addWidget(m_replace);
    auto *group = new QButtonGroup(this);
    group->addButton(m_merge);
    group->addButton(m_replace);
    m_preview = new QLabel(previewText());
    m_preview->setWordWrap(true);
    m_preview->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Maximum);
    layout->addWidget(m_preview);
    m_warning = new QLabel;
    m_warning->setWordWrap(true);
    m_warning->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Maximum);
    layout->addWidget(m_warning);
    connect(m_merge, &QRadioButton::toggled, this, &CommandImportDialog::refreshWarning);
    refreshWarning();
    layout->addStretch(1);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    buttons->button(QDialogButtonBox::Ok)->setText(QStringLiteral("Импортировать"));
    buttons->button(QDialogButtonBox::Cancel)->setText(QStringLiteral("Отмена"));
    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    layout->addWidget(buttons);
    adjustSize();
    resize(width(), qRound(height() * 1.2));
}

QString CommandImportDialog::previewText() const
{
    if (m_stats.isEmpty())
        return QStringLiteral("Локальных задач: %1. Превью недоступно.").arg(m_localCount);
    QStringList lines{
        QStringLiteral("Локальных задач: %1, в файле: %2.").arg(m_localCount).arg(m_stats.value(QStringLiteral("total_imported")).toInt()),
        QStringLiteral("Будет обновлено: %1, добавлено: %2.")
            .arg(m_stats.value(QStringLiteral("updated")).toInt())
            .arg(m_stats.value(QStringLiteral("added")).toInt()),
    };
    QStringList extra;
    if (const int n = m_stats.value(QStringLiteral("added_categories")).toInt())
        extra.append(QStringLiteral("новых разделов: %1").arg(n));
    if (const int n = m_stats.value(QStringLiteral("skipped_invalid")).toInt())
        extra.append(QStringLiteral("пропущено невалидных: %1").arg(n));
    if (const int n = m_stats.value(QStringLiteral("duplicate_iids")).toInt())
        extra.append(QStringLiteral("повторов в файле: %1").arg(n));
    if (!extra.isEmpty())
        lines.append(QStringLiteral("Дополнительно: %1.").arg(extra.join(QStringLiteral(", "))));
    return lines.join(QLatin1Char('\n'));
}

void CommandImportDialog::refreshWarning()
{
    if (m_replace->isChecked()) {
        m_warning->setText(QStringLiteral("Внимание: режим Заменить удалит текущие задачи и локальные изменения."));
        m_warning->setVisible(true);
    } else {
        m_warning->setText(QString());
        m_warning->setVisible(false);
    }
}

QString CommandImportDialog::selectedMode() const
{
    return m_replace->isChecked() ? QStringLiteral("replace") : QStringLiteral("merge");
}

// --- CommandConflictDialog -----------------------------------------------------------------

CommandConflictDialog::CommandConflictDialog(const QJsonArray &conflicts, QWidget *parent, int maxShown) : QDialog(parent)
{
    setSizeGripEnabled(true);
    setWindowTitle(QStringLiteral("Конфликты импорта"));
    setMinimumWidth(480);
    auto *layout = new QVBoxLayout(this);
    const int count = int(conflicts.size());
    QString head;
    if (count % 10 == 1 && count % 100 != 11)
        head = QStringLiteral("Найдено расхождение: %1. Это та же задача, ").arg(count);
    else if (count % 10 >= 2 && count % 10 <= 4 && (count % 100 < 12 || count % 100 > 14))
        head = QStringLiteral("Найдено расхождения: %1. Это те же задачи, ").arg(count);
    else
        head = QStringLiteral("Найдено расхождений: %1. Это те же задачи, ").arg(count);
    auto *info = new QLabel(head + QStringLiteral("но другое имя или другая категория. Выберите, что делать "
                                                  "со всеми такими задачами. Содержимое команд обновится из файла в любом случае."));
    info->setWordWrap(true);
    info->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Maximum);
    layout->addWidget(info);
    m_list = new QListWidget;
    m_list->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Expanding);
    for (int i = 0; i < qMin(count, maxShown); ++i) {
        const QJsonObject c = conflicts.at(i).toObject();
        const QString local = QStringLiteral("%1 → \"%2\"").arg(formatPath(c.value(QStringLiteral("local_path"))),
                                                               c.value(QStringLiteral("local_name")).toString());
        const QString imported = QStringLiteral("%1 → \"%2\"").arg(formatPath(c.value(QStringLiteral("imported_path"))),
                                                                  c.value(QStringLiteral("imported_name")).toString());
        m_list->addItem(QStringLiteral("Моя: %1\nИз файла: %2").arg(local, imported));
    }
    if (count > maxShown)
        m_list->addItem(QStringLiteral("... и еще %1").arg(count - maxShown));
    m_list->setMaximumHeight(220);
    layout->addWidget(m_list);
    m_mine = new QRadioButton(QStringLiteral("Оставить мои имена и места (рекомендуется)"));
    m_mine->setChecked(true);
    m_mine->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
    m_mine->setToolTip(QStringLiteral("Имена и позиции в дереве не меняются, остальное обновляется из файла."));
    layout->addWidget(m_mine);
    m_theirs = new QRadioButton(QStringLiteral("Взять имена и места из файла"));
    m_theirs->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
    m_theirs->setToolTip(QStringLiteral("Имена перезаписываются, задачи перемещаются в категории из файла."));
    layout->addWidget(m_theirs);
    auto *group = new QButtonGroup(this);
    group->addButton(m_mine);
    group->addButton(m_theirs);
    m_applyAll = new QCheckBox(QStringLiteral("Применить ко всем конфликтам и больше не спрашивать"));
    m_applyAll->setChecked(true);
    m_applyAll->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
    m_applyAll->setToolTip(QStringLiteral("Решение действует на все конфликты этого импорта."));
    layout->addWidget(m_applyAll);
    layout->addStretch(1);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    buttons->button(QDialogButtonBox::Ok)->setText(QStringLiteral("Применить"));
    buttons->button(QDialogButtonBox::Cancel)->setText(QStringLiteral("Отмена"));
    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    layout->addWidget(buttons);
}

QJsonObject CommandConflictDialog::resolution() const
{
    const QString value = m_theirs->isChecked() ? QStringLiteral("theirs") : QStringLiteral("mine");
    return QJsonObject{{QStringLiteral("name"), value}, {QStringLiteral("parent"), value}};
}

} // namespace dno
