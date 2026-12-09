#include "ui/tools/restoreimage.h"

#include "core/coreconnection.h"
#include "ui/common/hintlabel.h"
#include "ui/tools/clonemodel.h"
#include "ui/tools/clonewizard.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QStandardItemModel>
#include <QVBoxLayout>

namespace dno {

namespace {

constexpr qint64 Mib = 1024 * 1024;

QString str(const QJsonObject &object, const char *key)
{
    return object.value(QLatin1String(key)).toString();
}

qint64 num(const QJsonObject &object, const char *key)
{
    return qint64(object.value(QLatin1String(key)).toDouble());
}

const QString titleText = QStringLiteral("Восстановить из образа");

// Действия плана, при которых раздел образа переносится на цель.
bool activeAction(const QString &action)
{
    return action == QLatin1String("replace") || action == QLatin1String("free") || action == QLatin1String("merge");
}

} // namespace

RestoreImageDialog::RestoreImageDialog(CoreConnection *connection, const Target &target, const QString &imageDir,
                                       QWidget *parent)
    : QDialog(parent), m_connection(connection), m_target(target), m_imageDir(imageDir)
{
    setWindowTitle(titleText);
    setMinimumWidth(620);
    auto *layout = new QVBoxLayout(this);
    auto *form = new QFormLayout;
    auto *fileRow = new QHBoxLayout;
    m_path = new QLineEdit;
    m_path->setReadOnly(true);
    m_path->setPlaceholderText(QStringLiteral("Файл образа .dnoimg"));
    auto *browse = new QPushButton(QStringLiteral("Открыть…"));
    fileRow->addWidget(m_path, 1);
    fileRow->addWidget(browse);
    form->addRow(QStringLiteral("Образ:"), fileRow);
    m_partition = new QComboBox;
    m_partition->setEnabled(false);
    form->addRow(QStringLiteral("Раздел образа:"), m_partition);
    m_targetText = new QLabel(QStringLiteral("%1: %2").arg(target.host, target.text));
    m_targetText->setWordWrap(true);
    m_targetText->setTextInteractionFlags(Qt::TextSelectableByMouse);
    form->addRow(QStringLiteral("Куда:"), m_targetText);
    m_method = new QComboBox;
    m_method->setEnabled(false);
    form->addRow(QStringLiteral("Способ:"), m_method);
    m_reboot = new QCheckBox(QStringLiteral("Разрешить перезагрузку хоста"));
    m_reboot->setToolTip(QStringLiteral("Занятый раздел, который нельзя отключить на работающей системе (например /var), "
                                        "заменяется с перезагрузкой хоста"));
    form->addRow(QString(), m_reboot);
    layout->addLayout(form);
    m_hint = new HintLabel(QStringLiteral("Откройте образ, сохранённый клонированием разделов"));
    m_hint->setWordWrap(true);
    m_hint->setTextInteractionFlags(Qt::TextSelectableByMouse);
    layout->addWidget(m_hint);
    layout->addStretch(1);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Cancel);
    m_restore = buttons->addButton(QStringLiteral("Восстановить"), QDialogButtonBox::AcceptRole);
    m_restore->setEnabled(false);
    layout->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::accepted, this, &RestoreImageDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &RestoreImageDialog::reject);
    connect(browse, &QPushButton::clicked, this, [this] { openImage(); });
    connect(m_partition, &QComboBox::currentIndexChanged, this, [this] {
        if (m_syncing)
            return;
        // Другой раздел образа: способ выбирается заново по его плану.
        m_choice.clear();
        requestPlan();
    });
    connect(m_method, &QComboBox::currentIndexChanged, this, [this] {
        if (m_syncing)
            return;
        m_choice = m_method->currentData().toString();
        requestPlan();
    });
    connect(m_reboot, &QCheckBox::toggled, this, [this] { requestPlan(); });
}

void RestoreImageDialog::openImage(const QString &path)
{
    QString file = path;
    if (file.isEmpty()) {
        file = QFileDialog::getOpenFileName(this, QStringLiteral("Открыть образ"),
                                            m_imageDir.isEmpty() ? QDir::homePath() : m_imageDir,
                                            CloneWizardDialog::imageFileFilter());
        if (file.isEmpty())
            return;
        file = QDir::toNativeSeparators(file);
    }
    m_hint->setText(QStringLiteral("Открытие образа…"));
    m_connection->request("POST", QStringLiteral("/clone/images/open"), QJsonObject{{QStringLiteral("path"), file}}, {},
                          this, [this, file](const ApiResult &result) {
                              if (!result.ok) {
                                  setNotReady(QStringLiteral("Образ не открыт: %1").arg(result.message));
                                  return;
                              }
                              m_imageDir = QFileInfo(file).absolutePath();
                              applyImage(result.object());
                          });
}

void RestoreImageDialog::applyImage(const QJsonObject &summary)
{
    m_imageId = str(summary, "id");
    m_imageName = str(summary, "name");
    m_path->setText(str(summary, "path"));
    m_choice.clear();
    m_syncing = true;
    m_partition->clear();
    int best = -1;
    int bestScore = -1;
    const QJsonArray disks = summary.value(QStringLiteral("inspect")).toObject().value(QStringLiteral("disks")).toArray();
    for (const QJsonValue &diskValue : disks) {
        for (const QJsonValue &value : diskValue.toObject().value(QStringLiteral("partitions")).toArray()) {
            const QJsonObject part = value.toObject();
            if (!part.value(QStringLiteral("available")).toBool())
                continue;
            QStringList bits{str(part, "fstype").isEmpty() ? QStringLiteral("без ФС") : str(part, "fstype")};
            if (!str(part, "label").isEmpty())
                bits.append(QStringLiteral("«%1»").arg(str(part, "label")));
            if (!str(part, "fstab_mount").isEmpty())
                bits.append(str(part, "fstab_mount"));
            QString text = QStringLiteral("%1 (%2), %3").arg(str(part, "path"), bits.join(QStringLiteral(", ")),
                                                              cloneSizeText(num(part, "size")));
            if (part.value(QStringLiteral("used")).isDouble() && str(part, "method") != QLatin1String("image"))
                text += QStringLiteral(", занято %1").arg(cloneSizeText(num(part, "used")));
            m_partition->addItem(text, str(part, "key"));
            // Раздел образа, похожий на цель (метка, точка, ФС), выбирается сразу.
            int score = 0;
            if (!m_target.label.isEmpty() && m_target.label == str(part, "label"))
                score += 4;
            if (!m_target.mount.isEmpty() && m_target.mount == str(part, "fstab_mount"))
                score += 4;
            if (!m_target.fstype.isEmpty() && m_target.fstype == str(part, "fstype"))
                score += 1;
            if (score > bestScore) {
                bestScore = score;
                best = m_partition->count() - 1;
            }
        }
    }
    m_partition->setCurrentIndex(best);
    m_partition->setEnabled(m_partition->count() > 0);
    m_syncing = false;
    if (m_imageId.isEmpty() || m_partition->count() == 0) {
        setNotReady(QStringLiteral("В образе нет разделов, которые можно восстановить"));
        return;
    }
    requestPlan();
}

bool RestoreImageDialog::relevant(const QString &value) const
{
    const qsizetype colon = value.indexOf(QLatin1Char(':'));
    if (colon < 0)
        return false;
    const QString action = value.left(colon);
    const QString ref = value.mid(colon + 1);
    if (!m_target.device.isEmpty()) {
        return ref == m_target.device
               && (action == QLatin1String("replace") || action == QLatin1String("replace_live")
                   || action == QLatin1String("replace_reboot") || action == QLatin1String("merge"));
    }
    if (action != QLatin1String("free"))
        return false;
    // Свободная область плана - по диску и началу: её начало может отличаться выравниванием.
    const qsizetype last = ref.lastIndexOf(QLatin1Char(':'));
    if (last < 0 || ref.left(last) != m_target.disk)
        return false;
    const qint64 origin = ref.mid(last + 1).toLongLong();
    return origin >= m_target.start - Mib && origin < m_target.start + m_target.size;
}

void RestoreImageDialog::requestPlan()
{
    const QString key = m_partition->currentData().toString();
    if (m_imageId.isEmpty() || key.isEmpty())
        return;
    m_ready = false;
    m_restore->setEnabled(false);
    QString pin = m_choice;
    if (pin.isEmpty() && !m_target.device.isEmpty())
        pin = QStringLiteral("replace:") + m_target.device;
    else if (pin.isEmpty())
        pin = QStringLiteral("free:%1:%2").arg(m_target.disk).arg(m_target.start);
    m_sentChoice = pin;
    const int seq = ++m_planSeq;
    const QJsonObject body{{QStringLiteral("source"), m_imageId},
                           {QStringLiteral("partitions"), QJsonArray{QJsonObject{{QStringLiteral("key"), key}}}},
                           {QStringLiteral("targets"), QJsonArray{m_target.iid}},
                           {QStringLiteral("pins"), QJsonObject{{m_target.iid, QJsonObject{{key, pin}}}}},
                           {QStringLiteral("allow_reboot"), m_reboot->isChecked()}};
    m_hint->setText(QStringLiteral("Проверка…"));
    m_connection->request("POST", QStringLiteral("/clone/plan"), body, {}, this, [this, seq](const ApiResult &result) {
        if (seq != m_planSeq)
            return;
        if (!result.ok) {
            setNotReady(result.code == QLatin1String("stale")
                            ? QStringLiteral("Разметка хоста прочитана давно или образ закрыт: обновите разметку и откройте образ заново")
                            : QStringLiteral("План не построен: %1").arg(result.message));
            return;
        }
        applyPlan(result.object());
    });
}

void RestoreImageDialog::applyPlan(const QJsonObject &plan)
{
    // Ответы на прежние запросы плана больше не нужны.
    ++m_planSeq;
    const QJsonObject item = plan.value(QStringLiteral("targets")).toArray().first().toObject();
    m_row = item.value(QStringLiteral("rows")).toArray().first().toObject();
    m_planHash = str(plan, "plan_hash");
    QList<QJsonObject> choices;
    for (const QJsonValue &value : m_row.value(QStringLiteral("choices")).toArray()) {
        if (relevant(str(value.toObject(), "value")))
            choices.append(value.toObject());
    }
    QString firstEnabled;
    for (const QJsonObject &choice : std::as_const(choices)) {
        if (choice.value(QStringLiteral("enabled")).toBool()) {
            firstEnabled = str(choice, "value");
            break;
        }
    }
    const QString chosen = str(m_row, "choice");
    const bool matched = relevant(chosen) && activeAction(str(m_row, "action"));
    if (!matched && !firstEnabled.isEmpty() && firstEnabled != m_sentChoice) {
        // Закреплённый выбор недоступен (например, смонтированный раздел заменяется на лету): первый доступный.
        m_choice = firstEnabled;
        requestPlan();
        return;
    }
    m_syncing = true;
    m_method->clear();
    auto *model = qobject_cast<QStandardItemModel *>(m_method->model());
    for (const QJsonObject &choice : std::as_const(choices)) {
        m_method->addItem(str(choice, "text"), str(choice, "value"));
        const int row = m_method->count() - 1;
        const QString reason = str(choice, "reason");
        if (!reason.isEmpty())
            m_method->setItemData(row, reason, Qt::ToolTipRole);
        if (model && !choice.value(QStringLiteral("enabled")).toBool())
            model->item(row)->setEnabled(false);
    }
    m_method->setCurrentIndex(m_method->findData(matched ? chosen : m_sentChoice));
    m_method->setEnabled(m_method->count() > 1);
    m_syncing = false;
    if (matched) {
        m_choice = chosen;
        QStringList lines;
        const QString action = str(m_row, "action");
        if (action == QLatin1String("free"))
            lines.append(QStringLiteral("Новый раздел %1 на %2").arg(cloneSizeText(num(m_row, "size")), str(m_row, "disk")));
        if (!str(m_row, "mount").isEmpty())
            lines.append(QStringLiteral("Подключение: %1 (строка в /etc/fstab)").arg(str(m_row, "mount")));
        lines += m_row.value(QStringLiteral("warnings")).toVariant().toStringList();
        m_hint->setText(lines.join(QLatin1Char('\n')));
        m_ready = !m_planHash.isEmpty();
        m_restore->setEnabled(m_ready);
        return;
    }
    // Причина: недоступный вариант этой цели, место, поток образа.
    QString reason;
    for (const QJsonObject &choice : std::as_const(choices)) {
        if (!choice.value(QStringLiteral("enabled")).toBool() && !str(choice, "reason").isEmpty()) {
            reason = str(choice, "reason");
            break;
        }
    }
    const qint64 need = num(m_row, "min_size");
    if (reason.isEmpty() && choices.isEmpty() && !str(m_row, "reason").isEmpty() && need <= m_target.size)
        reason = str(m_row, "reason");
    if (reason.isEmpty() && need > m_target.size) {
        reason = (m_target.device.isEmpty() ? QStringLiteral("Свободного места меньше, чем нужно разделу образа: не меньше %1")
                                            : QStringLiteral("Раздел меньше, чем нужно разделу образа: не меньше %1"))
                     .arg(cloneSizeText(need));
    }
    if (reason.isEmpty()) {
        reason = m_target.device.isEmpty() ? QStringLiteral("В это свободное место раздел образа не восстановить")
                                           : QStringLiteral("Этот раздел нельзя заменить: он используется или нужен "
                                                            "работающей системе");
    }
    if (reason.contains(QStringLiteral("Разрешить перезагрузку целей")))
        reason = QStringLiteral("Нужна перезагрузка хоста: включите «Разрешить перезагрузку хоста»");
    setNotReady(reason);
}

void RestoreImageDialog::setNotReady(const QString &reason)
{
    m_ready = false;
    m_restore->setEnabled(false);
    m_hint->setText(reason);
}

QJsonObject RestoreImageDialog::runBody() const
{
    const QString key = m_partition->currentData().toString();
    return {{QStringLiteral("action"), QStringLiteral("clone")},
            {QStringLiteral("source"), m_imageId},
            {QStringLiteral("partitions"), QJsonArray{QJsonObject{{QStringLiteral("key"), key}}}},
            {QStringLiteral("targets"), QJsonArray{m_target.iid}},
            {QStringLiteral("pins"), QJsonObject{{m_target.iid, QJsonObject{{key, m_choice}}}}},
            {QStringLiteral("allow_reboot"), m_reboot->isChecked()},
            {QStringLiteral("options"), QJsonObject{{QStringLiteral("transport"), QStringLiteral("relay")},
                                                    {QStringLiteral("parallel"), 1},
                                                    {QStringLiteral("compression"), QStringLiteral("auto")},
                                                    {QStringLiteral("screen"), false},
                                                    {QStringLiteral("confirm"), true},
                                                    {QStringLiteral("plan_hash"), m_planHash}}}};
}

QString RestoreImageDialog::confirmText() const
{
    QString text = QStringLiteral("Восстановить на хосте %1 раздел образа «%2»:\n%3\n\nКуда: %4\nСпособ: %5")
                       .arg(m_target.host, m_imageName, m_partition->currentText(), m_target.text, m_method->currentText());
    const QStringList warnings = m_row.value(QStringLiteral("warnings")).toVariant().toStringList();
    if (!warnings.isEmpty())
        text += QStringLiteral("\n\nВнимание:\n") + warnings.join(QLatin1Char('\n'));
    return text + QStringLiteral("\n\nПродолжить?");
}

void RestoreImageDialog::accept()
{
    if (!m_ready)
        return;
    QMessageBox box(QMessageBox::Warning, titleText, confirmText(), QMessageBox::Yes | QMessageBox::No, this);
    box.setDefaultButton(QMessageBox::No);
    box.button(QMessageBox::Yes)->setText(QStringLiteral("Восстановить"));
    if (box.exec() != QMessageBox::Yes)
        return;
    QDialog::accept();
}

} // namespace dno
