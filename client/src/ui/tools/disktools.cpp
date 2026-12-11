#include "ui/tools/disktools.h"

#include "protocol/configfile.h"
#include "ui/common/hintlabel.h"
#include "ui/common/icons.h"
#include "ui/common/viewstate.h"
#include "ui/tools/clonewizard.h"
#include "ui/tools/efiboot.h"
#include "ui/tools/partitioneditor.h"
#include "ui/tools/recoveryinstall.h"
#include "ui/tools/remoteinstall.h"
#include "ui/tools/snapshots.h"

#include <QButtonGroup>
#include <QCloseEvent>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QRadioButton>
#include <QSettings>
#include <QStackedWidget>
#include <QStyle>
#include <QVBoxLayout>

namespace dno {

namespace {

struct ToolInfo {
    const char *icon;
    QString title;
    QString description;
};

ToolInfo toolInfo(int tool)
{
    switch (tool) {
    case DiskToolsDialog::SnapshotsTool:
        return {"snapshot", QStringLiteral("Снимки / и /home"),
                QStringLiteral("Создать снимок системы и домашних папок перед уроком, восстановить его сразу на всех "
                               "отмеченных хостах или удалить старые снимки")};
    case DiskToolsDialog::ProfilesTool:
        return {"user_folders", QStringLiteral("Папки пользователей"),
                QStringLiteral("Сохранить домашние папки пользователей на этот компьютер и развернуть их на хостах "
                               "или в шаблон новых пользователей /etc/skel")};
    case DiskToolsDialog::CloneHostsTool:
        return {"info_disk", QStringLiteral("С хоста на хосты"),
                QStringLiteral("Перенести разделы одного хоста на много машин: анализ разметки целей, план раскладки, "
                               "ход по каждой цели")};
    case DiskToolsDialog::CloneSaveTool:
        return {"menu_download", QStringLiteral("С хоста в образ"),
                QStringLiteral("Сохранить разделы хоста в файл образа на этом компьютере, чтобы переносить их позже")};
    case DiskToolsDialog::CloneImageTool:
        return {"menu_upload", QStringLiteral("Из образа на хосты"),
                QStringLiteral("Перенести разделы из сохранённого образа на много машин без хоста-источника")};
    case DiskToolsDialog::PartitionEditorTool:
        return {"info_storage", QStringLiteral("Редактор разделов"),
                QStringLiteral("Полноценная разметка дисков хоста по SSH: создать, удалить, изменить размер и "
                               "переместить раздел, форматировать, метки, тип и флаги, проверка ФС, новая таблица, "
                               "подключение и отключение")};
    case DiskToolsDialog::EfiBootTool:
        return {"efi_boot", QStringLiteral("Загрузка EFI"),
                QStringLiteral("Записи загрузки UEFI хоста: порядок загрузки, новая запись по разделу EFI и файлу "
                               "загрузчика, включение и отключение, загрузка один раз, восстановление записей")};
    case DiskToolsDialog::InstallTool:
        return {"topo_linux", QStringLiteral("Установка с ISO"),
                QStringLiteral("Установить систему на хост с образа ISO этого компьютера: образ записывается в раздел "
                               "хоста, хост загружается в установщик, установку вы ведёте через его экран по VNC")};
    case DiskToolsDialog::RecoveryInstallTool:
        return {"recovery", QStringLiteral("Массовая установка"),
                QStringLiteral("Проверить файловую систему и место на разделе EFI каждого хоста. Установить "
                               "или обновить DNO Recovery на подходящих хостах без перезагрузки")};
    case DiskToolsDialog::RecoveryRestoreTool:
        return {"snapshot_restore", QStringLiteral("Восстановление"),
                QStringLiteral("Подключиться к работающему DNO Recovery или перезагрузить в него хост "
                               "для работы с разделами и загрузкой EFI")};
    default:
        return {"", QString(), QString()};
    }
}

bool isCloneTool(int tool)
{
    return tool == DiskToolsDialog::CloneHostsTool || tool == DiskToolsDialog::CloneSaveTool
           || tool == DiskToolsDialog::CloneImageTool;
}

const QString chooserTitle = QStringLiteral("Диски и резервные копии: выбор инструмента");

} // namespace

DiskToolsDialog::DiskToolsDialog(CoreConnection *connection, const QJsonArray &tree, QWidget *parent)
    : QDialog(parent), m_connection(connection), m_tree(tree)
{
    setSizeGripEnabled(true);
    // Окно разворачивается во весь экран, как обычное.
    setWindowFlags(windowFlags() | Qt::WindowMinimizeButtonHint | Qt::WindowMaximizeButtonHint);
    setWindowTitle(chooserTitle);
    setMinimumWidth(640);
    resize(1200, 780);

    auto *layout = new QVBoxLayout(this);
    m_stack = new QStackedWidget;
    // Скрытые страницы (выбор варианта или инструмент) не задают окну минимальный размер.
    connect(m_stack, &QStackedWidget::currentChanged, this, [this] {
        for (int index = 0; index < m_stack->count(); ++index) {
            QWidget *page = m_stack->widget(index);
            page->setSizePolicy(page == m_stack->currentWidget()
                                    ? QSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred)
                                    : QSizePolicy(QSizePolicy::Ignored, QSizePolicy::Ignored));
        }
        m_stack->updateGeometry();
    });
    layout->addWidget(m_stack, 1);
    m_chooser = buildChooser();
    m_stack->addWidget(m_chooser);

    // Общая строка: состояние (выбора или инструмента) и кнопки шагов.
    m_bottom = new QHBoxLayout;
    m_chooserStatus = new QLabel(QStringLiteral("Выберите вариант и нажмите «Далее»"));
    m_bottom->addWidget(m_chooserStatus, 1);
    // «В начало» - к выбору инструмента с любого шага мастера.
    m_home = new QPushButton(icons::icon(QStringLiteral("menu_home")), QStringLiteral("В начало"));
    m_home->setProperty("dnoIconKey", QStringLiteral("menu_home"));
    m_home->setToolTip(QStringLiteral("Вернуться к выбору инструмента"));
    m_home->setAutoDefault(false);
    m_bottom->addWidget(m_home);
    m_back = new QPushButton(QStringLiteral("< Назад"));
    m_next = new QPushButton(QStringLiteral("Далее >"));
    m_next->setDefault(true);
    m_close = new QPushButton(QStringLiteral("Закрыть"));
    m_bottom->addWidget(m_back);
    m_bottom->addWidget(m_next);
    m_bottom->addWidget(m_close);
    layout->addLayout(m_bottom);
    connect(m_home, &QPushButton::clicked, this, [this] { showChooser(); });
    connect(m_back, &QPushButton::clicked, this, &DiskToolsDialog::goBack);
    connect(m_next, &QPushButton::clicked, this, &DiskToolsDialog::goNext);
    connect(m_close, &QPushButton::clicked, this, &DiskToolsDialog::reject);

    m_settings = new QSettings(ViewState::fileName(), configfile::settingsFormat(), this);
    m_settings->beginGroup(QStringLiteral("disk_tools"));
    const QByteArray geometry = m_settings->value(QStringLiteral("geometry")).toByteArray();
    if (!geometry.isEmpty())
        restoreGeometry(geometry);
    // Отмечен последний выбранный вариант: «Далее» (Enter) открывает его снова.
    selectTool(m_settings->value(QStringLiteral("last"), int(SnapshotsTool)).toInt());
    if (QRadioButton *button = toolButton(selectedTool()))
        button->setFocus();
    syncNavigation();
}

QWidget *DiskToolsDialog::buildChooser()
{
    auto *page = new QWidget;
    auto *layout = new QVBoxLayout(page);
    layout->setContentsMargins(0, 0, 0, 0);
    auto *intro = new HintLabel(QStringLiteral("Выберите, что нужно сделать, и нажмите «Далее». Кнопка «Назад» "
                                               "инструмента возвращает к этому выбору."));
    intro->setWordWrap(true);
    layout->addWidget(intro);

    m_choice = new QButtonGroup(this);
    // Плитки - сетка 2 x 3 с одинаковыми ячейками: пустые ячейки держат размер плиток.
    auto *groups = new QGridLayout;
    groups->setSpacing(6);
    for (int row = 0; row < GridRows; ++row)
        groups->setRowStretch(row, 1);
    for (int column = 0; column < GridColumns; ++column)
        groups->setColumnStretch(column, 1);
    const auto group = [this](const QString &title, const QList<int> &tools) {
        auto *box = new QGroupBox(title);
        auto *boxLayout = new QVBoxLayout(box);
        boxLayout->setContentsMargins(8, 4, 8, 6);
        boxLayout->setSpacing(2);
        for (int tool : tools) {
            const ToolInfo info = toolInfo(tool);
            auto *button = new QRadioButton(info.title);
            QFont bold = button->font();
            bold.setBold(true);
            button->setFont(bold);
            button->setIcon(icons::icon(QLatin1String(info.icon)));
            button->setProperty("dnoIconKey", QLatin1String(info.icon));
            button->setIconSize(QSize(32, 32));
            // Двойной щелчок - выбрать и сразу «Далее».
            button->installEventFilter(this);
            m_choice->addButton(button, tool);
            m_buttons.append(button);
            auto *description = new HintLabel(info.description);
            description->setWordWrap(true);
            // Пояснение - под значком, с его левого края (индикатор и отступ): так тексту остаётся больше места.
            const int indent = button->style()->pixelMetric(QStyle::PM_ExclusiveIndicatorWidth, nullptr, button)
                               + button->style()->pixelMetric(QStyle::PM_RadioButtonLabelSpacing, nullptr, button);
            description->setContentsMargins(indent, 0, 0, 4);
            boxLayout->addWidget(button);
            boxLayout->addWidget(description);
        }
        boxLayout->addStretch(1);
        return box;
    };
    const auto place = [this, groups](QWidget *tile) {
        const int index = int(m_tiles.size());
        m_tiles.append(tile);
        groups->addWidget(tile, index / GridColumns, index % GridColumns);
    };
    place(group(QStringLiteral("Снимки ФС"), {SnapshotsTool, ProfilesTool}));
    place(group(QStringLiteral("Клонирование разделов"), {CloneHostsTool, CloneSaveTool, CloneImageTool}));
    place(group(QStringLiteral("Разметка дисков"), {PartitionEditorTool, EfiBootTool}));
    place(group(QStringLiteral("Установка системы"), {InstallTool}));
    place(group(QStringLiteral("Рекавери"), {RecoveryInstallTool, RecoveryRestoreTool}));
    layout->addLayout(groups, 1);
    connect(m_choice, &QButtonGroup::idToggled, this, [this](int, bool on) {
        if (on)
            syncNavigation();
    });
    return page;
}

bool DiskToolsDialog::eventFilter(QObject *watched, QEvent *event)
{
    if (event->type() == QEvent::MouseButtonDblClick) {
        if (auto *button = qobject_cast<QRadioButton *>(watched); button && m_buttons.contains(button)) {
            button->setChecked(true);
            goNext();
            return true;
        }
    }
    return QDialog::eventFilter(watched, event);
}

int DiskToolsDialog::selectedTool() const
{
    return m_choice->checkedId();
}

void DiskToolsDialog::selectTool(int tool)
{
    if (QRadioButton *button = toolButton(tool))
        button->setChecked(true);
}

QRadioButton *DiskToolsDialog::toolButton(int tool) const
{
    return tool >= 0 && tool < m_buttons.size() ? m_buttons.at(tool) : nullptr;
}

QLabel *DiskToolsDialog::status() const
{
    return m_toolStatus ? m_toolStatus.data() : m_chooserStatus;
}

SnapshotsDialog *DiskToolsDialog::snapshots() const
{
    return qobject_cast<SnapshotsDialog *>(m_tool.data());
}

CloneWizardDialog *DiskToolsDialog::clone() const
{
    return qobject_cast<CloneWizardDialog *>(m_tool.data());
}

PartitionEditorDialog *DiskToolsDialog::partitionEditor() const
{
    return qobject_cast<PartitionEditorDialog *>(m_tool.data());
}

RecoveryInstallDialog *DiskToolsDialog::recoveryInstall() const
{
    return qobject_cast<RecoveryInstallDialog *>(m_tool.data());
}

EfiBootDialog *DiskToolsDialog::efiBoot() const
{
    return qobject_cast<EfiBootDialog *>(m_tool.data());
}

RemoteInstallDialog *DiskToolsDialog::install() const
{
    return qobject_cast<RemoteInstallDialog *>(m_tool.data());
}

QDialog *DiskToolsDialog::openTool(int tool)
{
    if (tool <= NoTool || tool >= ToolCount)
        return nullptr;
    if (m_tool && m_current == tool) {
        m_stack->setCurrentWidget(m_tool);
        return m_tool;
    }
    if (!releaseTool())
        return nullptr;
    const QJsonArray tree = m_treeProvider ? m_treeProvider() : m_tree;
    QDialog *dialog = nullptr;
    QLabel *status = nullptr;
    if (isCloneTool(tool)) {
        auto *clone = new CloneWizardDialog(m_connection, tree, this);
        clone->setVariant(tool == CloneSaveTool    ? CloneWizardDialog::HostToImage
                          : tool == CloneImageTool ? CloneWizardDialog::ImageToHosts
                                                   : CloneWizardDialog::HostToHosts);
        clone->setEmbedded();
        connect(clone, &CloneWizardDialog::navigationChanged, this, &DiskToolsDialog::syncNavigation);
        status = clone->status();
        dialog = clone;
    } else if (tool == RecoveryInstallTool) {
        auto *install = new RecoveryInstallDialog(m_connection, tree, this);
        connect(install, &RecoveryInstallDialog::runningChanged, this, &DiskToolsDialog::syncNavigation);
        status = install->status();
        dialog = install;
    } else if (tool == PartitionEditorTool || tool == RecoveryRestoreTool) {
        auto *editor = new PartitionEditorDialog(m_connection, tree, this, tool == RecoveryRestoreTool);
        editor->setEmbedded();
        connect(editor, &PartitionEditorDialog::runningChanged, this, &DiskToolsDialog::syncNavigation);
        status = editor->status();
        dialog = editor;
    } else if (tool == InstallTool) {
        auto *install = new RemoteInstallDialog(m_connection, tree, this);
        install->setEmbedded();
        connect(install, &RemoteInstallDialog::runningChanged, this, &DiskToolsDialog::syncNavigation);
        connect(install, &RemoteInstallDialog::navigationChanged, this, &DiskToolsDialog::syncNavigation);
        status = install->status();
        dialog = install;
    } else if (tool == EfiBootTool) {
        auto *efi = new EfiBootDialog(m_connection, tree, this);
        efi->setEmbedded();
        connect(efi, &EfiBootDialog::runningChanged, this, &DiskToolsDialog::syncNavigation);
        status = efi->status();
        dialog = efi;
    } else {
        auto *snapshots = new SnapshotsDialog(m_connection, tree, this);
        snapshots->setMode(tool == ProfilesTool ? SnapshotsDialog::ProfilesMode : SnapshotsDialog::SnapshotsMode);
        snapshots->setEmbedded();
        status = snapshots->status();
        dialog = snapshots;
    }
    m_tool = dialog;
    m_current = tool;
    selectTool(tool);
    m_stack->addWidget(dialog);
    // Строка состояния инструмента встаёт в общую строку вместо строки выбора; при закрытии
    // инструмента возвращается ему и удаляется вместе с ним.
    m_toolStatus = status;
    m_chooserStatus->hide();
    m_bottom->insertWidget(0, status, 1);
    status->show();
    // Заголовок окна - заголовок инструмента (у мастера в нём шаг).
    setWindowTitle(dialog->windowTitle());
    connect(dialog, &QWidget::windowTitleChanged, this, &QWidget::setWindowTitle);
    // «Закрыть» и Esc инструмента закрывают всё окно (вопросы инструмент уже задал).
    connect(dialog, &QDialog::finished, this, &DiskToolsDialog::toolFinished);
    m_stack->setCurrentWidget(dialog);
    dialog->show();
    m_settings->setValue(QStringLiteral("last"), tool);
    syncNavigation();
    return dialog;
}

SnapshotsDialog *DiskToolsDialog::openSnapshots(int tool)
{
    return qobject_cast<SnapshotsDialog *>(openTool(tool == ProfilesTool ? ProfilesTool : SnapshotsTool));
}

CloneWizardDialog *DiskToolsDialog::openClone(int tool)
{
    return qobject_cast<CloneWizardDialog *>(openTool(isCloneTool(tool) ? tool : CloneHostsTool));
}

PartitionEditorDialog *DiskToolsDialog::openPartitionEditor()
{
    return qobject_cast<PartitionEditorDialog *>(openTool(PartitionEditorTool));
}

EfiBootDialog *DiskToolsDialog::openEfiBoot()
{
    return qobject_cast<EfiBootDialog *>(openTool(EfiBootTool));
}

RemoteInstallDialog *DiskToolsDialog::openInstall()
{
    return qobject_cast<RemoteInstallDialog *>(openTool(InstallTool));
}

bool DiskToolsDialog::showChooser()
{
    if (!releaseTool())
        return false;
    m_stack->setCurrentWidget(m_chooser);
    if (QRadioButton *button = toolButton(selectedTool()))
        button->setFocus();
    syncNavigation();
    return true;
}

void DiskToolsDialog::goNext()
{
    if (CloneWizardDialog *wizard = clone()) {
        wizard->goNext();
        return;
    }
    if (RemoteInstallDialog *tool = install()) {
        tool->goNext();
        return;
    }
    if (!m_tool && selectedTool() != NoTool)
        openTool(selectedTool());
}

void DiskToolsDialog::goBack()
{
    // Первый шаг мастера и снимки: назад - к выбору.
    CloneWizardDialog *wizard = clone();
    if (wizard && wizard->currentPage() != CloneWizardDialog::SourcePage)
        wizard->goBack();
    else if (RemoteInstallDialog *tool = install(); tool && tool->currentPage() != RemoteInstallDialog::PreparePage)
        tool->goBack();
    else if (m_tool)
        showChooser();
}

void DiskToolsDialog::syncNavigation()
{
    // «В начало» - у мастера клонирования: у остальных инструментов к выбору ведёт «Назад».
    m_home->setVisible(clone() != nullptr);
    if (CloneWizardDialog *wizard = clone()) {
        // Кнопки мастера скрыты, их состояние повторяют общие.
        const int page = wizard->currentPage();
        m_back->setEnabled(page == CloneWizardDialog::SourcePage ? !wizard->isRunning() : wizard->backButton()->isEnabled());
        m_next->setVisible(page != CloneWizardDialog::RunPage);
        m_next->setText(wizard->nextButton()->text());
        m_next->setEnabled(wizard->nextButton()->isEnabled());
        m_close->setVisible(wizard->closeAllowed());
        m_home->setEnabled(!wizard->isRunning());
    } else if (RecoveryInstallDialog *tool = recoveryInstall()) {
        m_back->setEnabled(!tool->isRunning());
        m_next->hide();
        m_close->show();
    } else if (PartitionEditorDialog *editor = partitionEditor()) {
        // Во время операции с разметкой к выбору не вернуться: окно редактора держит её ход.
        m_back->setEnabled(!editor->isRunning());
        m_next->hide();
        m_close->show();
    } else if (RemoteInstallDialog *tool = install()) {
        // Во время установки назад не вернуться: окно держит её ход.
        m_back->setEnabled(!tool->isRunning());
        m_next->setVisible(tool->currentPage() == RemoteInstallDialog::PreparePage);
        m_next->setText(QStringLiteral("Далее >"));
        m_next->setEnabled(tool->canGoNext());
        m_close->show();
    } else if (EfiBootDialog *efi = efiBoot()) {
        // Во время изменения записей к выбору не вернуться: окно держит ход операции.
        m_back->setEnabled(!efi->isRunning());
        m_next->hide();
        m_close->show();
    } else if (m_tool) {
        m_back->setEnabled(true);
        m_next->hide();
        m_close->show();
    } else {
        m_back->setEnabled(false);
        m_next->show();
        m_next->setText(QStringLiteral("Далее >"));
        m_next->setEnabled(selectedTool() != NoTool);
        m_close->show();
    }
}

bool DiskToolsDialog::releaseTool()
{
    if (!m_tool)
        return true;
    // Инструмент закрывается сам: спрашивает об идущей операции и сохраняет свой вид.
    if (!m_tool->close())
        return false;
    discardTool();
    return true;
}

void DiskToolsDialog::discardTool()
{
    QDialog *tool = m_tool;
    if (tool) {
        tool->disconnect(this);
        m_stack->removeWidget(tool);
        if (QLabel *status = m_toolStatus) {
            m_bottom->removeWidget(status);
            status->hide();
            status->setParent(tool);
        }
        tool->deleteLater();
    }
    m_tool = nullptr;
    m_toolStatus = nullptr;
    m_current = NoTool;
    m_chooserStatus->show();
    m_stack->setCurrentWidget(m_chooser);
    setWindowTitle(chooserTitle);
    syncNavigation();
}

void DiskToolsDialog::toolFinished()
{
    discardTool();
    if (m_finishing)
        return;
    m_finishing = true;
    saveState();
    QDialog::reject();
    m_finishing = false;
}

void DiskToolsDialog::handleEvent(const QString &type, const QJsonObject &data)
{
    if (type.startsWith(QLatin1String("snapshots."))) {
        if (SnapshotsDialog *tool = snapshots())
            tool->handleEvent(type, data);
    } else if (type.startsWith(QLatin1String("clone."))) {
        // Клонирование ведут мастер и «Восстановить из образа» редактора разделов.
        if (CloneWizardDialog *tool = clone())
            tool->handleEvent(type, data);
        else if (PartitionEditorDialog *tool = partitionEditor())
            tool->handleEvent(type, data);
    } else if (type.startsWith(QLatin1String("partitions."))) {
        if (RecoveryInstallDialog *tool = recoveryInstall())
            tool->handleEvent(type, data);
        else if (PartitionEditorDialog *tool = partitionEditor())
            tool->handleEvent(type, data);
        else if (EfiBootDialog *tool = efiBoot())
            tool->handleEvent(type, data);
        else if (RemoteInstallDialog *tool = install())
            tool->handleEvent(type, data);
    }
}

void DiskToolsDialog::saveState()
{
    m_settings->setValue(QStringLiteral("geometry"), saveGeometry());
}

void DiskToolsDialog::reject()
{
    if (!releaseTool())
        return;
    saveState();
    QDialog::reject();
}

void DiskToolsDialog::closeEvent(QCloseEvent *event)
{
    if (!releaseTool()) {
        event->ignore();
        return;
    }
    saveState();
    event->accept();
}

} // namespace dno
