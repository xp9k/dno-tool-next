#pragma once

// «Диски и резервные копии»: одно окно для снимков ФС, клонирования и разметки разделов. Первая
// страница - выбор инструмента и варианта работы (снимки / и /home, папки пользователей, перенос
// разделов с хоста на хосты, сохранение образа, перенос из образа, редактор разделов, записи загрузки
// EFI, установка системы с ISO, Рекавери; группы - плитки сетки 2 x 3), затем выбранный инструмент
// (`SnapshotsDialog`, `CloneWizardDialog`, `PartitionEditorDialog`, `EfiBootDialog` или
// `RemoteInstallDialog` внутри окна). Кнопки «< Назад», «Далее >» и «Закрыть»
// общие для выбора и инструмента: у мастера они ведут по его шагам, «< Назад» с первого шага (и из
// снимков) возвращает к выбору, закрывая инструмент с его вопросами (идущая операция). Строка
// состояния инструмента стоит слева от кнопок. Последний выбор и вид окна - раздел [ui.disk_tools]
// config.conf.

#include <QDialog>
#include <QJsonArray>
#include <QJsonObject>
#include <QPointer>
#include <functional>

class QButtonGroup;
class QHBoxLayout;
class QLabel;
class QPushButton;
class QRadioButton;
class QSettings;
class QStackedWidget;

namespace dno {

class CoreConnection;
class CloneWizardDialog;
class EfiBootDialog;
class PartitionEditorDialog;
class RecoveryInstallDialog;
class RemoteInstallDialog;
class SnapshotsDialog;

class DiskToolsDialog : public QDialog
{
    Q_OBJECT

public:
    // Высота окна не следует за высотой по ширине (переносы подсказок, таблица, журнал): иначе Windows
    // при растягивании держит окно не ниже предпочтительной высоты содержимого.
    bool hasHeightForWidth() const override { return false; }
    // Варианты первой страницы; порядок - порядок пунктов.
    enum Tool { NoTool = -1, SnapshotsTool = 0, ProfilesTool, CloneHostsTool, CloneSaveTool, CloneImageTool,
                PartitionEditorTool, EfiBootTool, InstallTool, RecoveryInstallTool, RecoveryRestoreTool, ToolCount };
    // Сетка плиток первой страницы.
    static constexpr int GridRows = 2;
    static constexpr int GridColumns = 3;

    DiskToolsDialog(CoreConnection *connection, const QJsonArray &tree, QWidget *parent = nullptr);

    // Дерево хостов для инструмента берётся при его открытии (без источника - дерево конструктора).
    void setTreeProvider(std::function<QJsonArray()> provider) { m_treeProvider = std::move(provider); }
    // События snapshots.*, clone.* и partitions.* передаются открытому инструменту.
    void handleEvent(const QString &type, const QJsonObject &data);

    // Открыть вариант (открытый другой инструмент закрывается с его вопросами); nullptr - отказ закрыть прежний.
    QDialog *openTool(int tool);
    SnapshotsDialog *openSnapshots(int tool = SnapshotsTool);
    CloneWizardDialog *openClone(int tool = CloneHostsTool);
    PartitionEditorDialog *openPartitionEditor();
    EfiBootDialog *openEfiBoot();
    RemoteInstallDialog *openInstall();
    // Вернуться к выбору; false - инструмент не закрылся (операция, отказ в вопросе).
    bool showChooser();

    // Вариант, отмеченный на странице выбора.
    int selectedTool() const;
    void selectTool(int tool);
    int currentTool() const { return m_current; }
    SnapshotsDialog *snapshots() const;
    CloneWizardDialog *clone() const;
    PartitionEditorDialog *partitionEditor() const;
    RecoveryInstallDialog *recoveryInstall() const;
    EfiBootDialog *efiBoot() const;
    RemoteInstallDialog *install() const;
    // Плитки (группы) первой страницы в порядке сетки.
    QList<QWidget *> tiles() const { return m_tiles; }
    QRadioButton *toolButton(int tool) const;
    QPushButton *homeButton() const { return m_home; }
    QPushButton *backButton() const { return m_back; }
    QPushButton *nextButton() const { return m_next; }
    QPushButton *closeButton() const { return m_close; }
    QLabel *status() const;

public slots:
    void reject() override;

protected:
    void closeEvent(QCloseEvent *event) override;
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    QWidget *buildChooser();
    void goNext();
    void goBack();
    void syncNavigation();
    bool releaseTool();
    void discardTool();
    void toolFinished();
    void saveState();

    CoreConnection *m_connection;
    QJsonArray m_tree;
    std::function<QJsonArray()> m_treeProvider;
    QSettings *m_settings = nullptr;
    QStackedWidget *m_stack = nullptr;
    QWidget *m_chooser = nullptr;
    QButtonGroup *m_choice = nullptr;
    QHBoxLayout *m_bottom = nullptr;
    QLabel *m_chooserStatus = nullptr;
    QPointer<QLabel> m_toolStatus;
    QPushButton *m_home = nullptr;
    QPushButton *m_back = nullptr;
    QPushButton *m_next = nullptr;
    QPushButton *m_close = nullptr;
    QList<QRadioButton *> m_buttons;
    QList<QWidget *> m_tiles;
    QPointer<QDialog> m_tool;
    int m_current = NoTool;
    bool m_finishing = false;
};

} // namespace dno
