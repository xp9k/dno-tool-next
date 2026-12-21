#pragma once

// «Клонирование разделов»: мастер переноса разделов одного хоста или образа (источник) на много машин
// (цели) и сохранения разделов хоста в образ (папка на этом компьютере). Шаги: источник (дерево с
// радиокнопками или открытый образ, разметка полосами, выбор разделов, действие), цели и план
// (дерево с флажками, анализ, раскладка с правкой в ячейках), параметры (путь данных, сжатие, число
// одновременных целей, подтверждение), выполнение (ход по хостам и разделам с анимацией, журнал).
// Перенос на цели идёт в работающей системе или заданием DNO Recovery (цель перезагружается в Recovery,
// где ни один её раздел не подключён, ядро переносит разделы туда, затем цель возвращается в систему).
// Переносить можно отмеченные разделы или диск целиком (отметка диска в таблице источника): диск цели
// размечается заново, лишнее место остаётся, достаётся последнему разделу или делится между разделами данных.
// Работу выполняет ядро (`/clone/runs`, `/clone/plan`, события `clone.*`); вид окна и последние
// параметры запуска - раздел [ui.clone] config.conf.

#include "ui/tools/clonemodel.h"

#include <QDialog>
#include <QHash>
#include <QIcon>
#include <QJsonArray>
#include <QJsonObject>
#include <QPair>
#include <QSet>
#include <QStringList>

class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QPushButton;
class QRadioButton;
class QSettings;
class QSlider;
class QSplitter;
class QStackedWidget;
class QStandardItem;
class QStandardItemModel;
class QTextBrowser;
class QTimer;
class QTreeView;
class QTreeWidget;
class QTreeWidgetItem;

namespace dno {

class CoreConnection;
class DeviceTreeView;
class FlowAnimator;
class FlowProgressBar;
class HintLabel;

class CloneWizardDialog : public QDialog
{
    Q_OBJECT

public:
    enum Page { SourcePage = 0, TargetsPage, OptionsPage, RunPage, PageCount };
    // Вариант мастера: выбор на шаге «Источник» или заданный заранее (строки выбора источника и действия скрыты).
    enum Variant { AnyVariant = 0, HostToHosts, HostToImage, ImageToHosts };
    enum PartColumn { PartNameColumn = 0, PartFsColumn, PartLabelColumn, PartMountColumn, PartSizeColumn, PartUsedColumn,
                      PartMethodColumn, PartStateColumn, PartColumnCount };
    enum TargetColumn { TargetHostColumn = 0 };
    // Части состояния цели в подсказке хоста дерева целей.
    enum TargetStatusPart { InspectStatus = 0, PlanStatus };
    // Отметка состояния цели на значке-мониторе: источник, нужен анализ, в очереди, идёт работа, ошибка
    // анализа, всё размещается, размещается часть, перенос невозможен, ничего не переносится.
    enum TargetBadge { NoBadge = 0, SourceBadge, QuestionBadge, QueuedBadge, BusyBadge, ErrorBadge, OkBadge, PartialBadge,
                       BlockedBadge, SkippedBadge };
    // Монитор темы (default, online, offline) с отметкой состояния.
    static QIcon targetStatusIcon(const QString &monitor, int badge);
    // Фильтр окна выбора файла образа (.dnoimg).
    static QString imageFileFilter();
    enum PlanColumn { PlanSourceColumn = 0, PlanNeedColumn, PlanActionColumn, PlanDeviceColumn, PlanSizeColumn,
                      PlanMountColumn, PlanNoteColumn, PlanColumnCount };
    enum RunColumn { RunHostColumn = 0, RunPhaseColumn, RunProgressColumn, RunBytesColumn, RunRateColumn, RunEtaColumn,
                     RunResultColumn, RunColumnCount };
    static constexpr int ChoiceRole = Qt::UserRole + 70;
    static constexpr int KeyRole = Qt::UserRole + 71;
    static constexpr int DiskRole = Qt::UserRole + 72;
    static constexpr int ProgressRole = Qt::UserRole + 72;
    static constexpr int FlowRole = Qt::UserRole + 73;
    // Целей в волне: от 1 до ParallelMax (предел ядра).
    static constexpr int ParallelMax = 32;

    CloneWizardDialog(CoreConnection *connection, const QJsonArray &tree, QWidget *parent = nullptr);

    void handleEvent(const QString &type, const QJsonObject &data);
    void setVariant(Variant variant);
    Variant variant() const { return m_variant; }
    // Окно внутри другого окна («Диски и резервные копии»): дочерний виджет, свою геометрию не хранит.
    void setEmbedded();

    int currentPage() const;
    // Переход на шаг без проверки (снимки руководства, тесты).
    void setPage(int page);
    bool canGoNext() const;
    // Шаги вперёд и назад, как кнопки мастера (их вызывает и окно-владелец со своими кнопками).
    void goNext();
    void goBack();
    // «Закрыть» доступна: во время проверки и переноса окно закрывается только через «Прервать».
    bool closeAllowed() const { return m_closeAllowed; }

    DeviceTreeView *sourceTree() const { return m_sourceTree; }
    DeviceTreeView *targetTree() const { return m_targetTree; }
    QTreeWidget *partitionTable() const { return m_parts; }
    PartitionBarWidget *sourceBar() const { return m_sourceBar; }
    // Полосы цели: как сейчас и после переноса по плану.
    PartitionBarWidget *currentBar() const { return m_currentBar; }
    PartitionBarWidget *planBar() const { return m_planBar; }
    QPushButton *closeButton() const { return m_close; }
    QTreeView *planView() const { return m_planView; }
    QStandardItemModel *planModel() const { return m_planModel; }
    QTreeWidget *runTree() const { return m_runTree; }
    FlowProgressBar *runProgress() const { return m_runProgress; }
    FlowAnimator *animator() const { return m_animator; }
    QPushButton *nextButton() const { return m_next; }
    QPushButton *backButton() const { return m_back; }
    QPushButton *analyzeButton() const { return m_analyze; }
    QPushButton *dryRunButton() const { return m_dryRun; }
    QPushButton *abortButton() const { return m_abort; }
    QCheckBox *confirmBox() const { return m_confirm; }
    QCheckBox *rebootBox() const { return m_reboot; }
    // Диск источника целиком (пусто - отмеченные разделы): новая таблица на диске цели, разделы на прежних местах.
    QString wholeDisk() const { return m_wholeDisk; }
    void setWholeDisk(const QString &path);
    // Диск цели для диска целиком: выбор окна, иначе диск с тем же путём, иначе первый.
    QString targetDiskFor(const QString &iid) const;
    void setTargetDisk(const QString &iid, const QString &path);
    QComboBox *targetDiskBox() const { return m_targetDisk; }
    QComboBox *alignBox() const { return m_align; }
    // Где выполнить перенос на цели: в работающей системе или заданием DNO Recovery.
    QComboBox *runModeBox() const { return m_runMode; }
    bool recoveryJobMode() const;
    QCheckBox *compressBox() const { return m_compress; }
    QSlider *parallelSlider() const { return m_parallel; }
    QCheckBox *screenBox() const { return m_screen; }
    QRadioButton *relayRadio() const { return m_relay; }
    QRadioButton *directRadio() const { return m_direct; }
    QPlainTextEdit *log() const { return m_log; }
    QRadioButton *imageSourceRadio() const { return m_fromImage; }
    QRadioButton *saveImageRadio() const { return m_toImage; }
    QLineEdit *savePathEdit() const { return m_savePath; }
    HintLabel *saveHint() const { return m_saveHint; }
    QLabel *status() const { return m_status; }
    QTextBrowser *summary() const { return m_summary; }

    // Анализ и план без ядра (тесты, снимки руководства).
    void applyInspect(const QString &iid, const QJsonObject &inspect);
    void applyPlan(const QJsonObject &plan);
    bool hasInspect(const QString &iid) const { return m_inspects.contains(iid); }
    const ClonePlan &plan() const { return m_plan; }
    // Открытый образ как источник (ответ /clone/images/open; тесты - без ядра).
    void applyImage(const QJsonObject &summary);
    // Источник - образ; действие - сохранить образ (только с хоста).
    bool imageSource() const;
    bool saveMode() const;
    // Итог проверки файла нового образа (ответ /clone/images/check).
    void setSaveFileState(bool ok, const QString &text, bool error);
    // Файл нового образа: путь поля, имя без расширения получает .dnoimg.
    QString saveFilePath() const;
    // Запуск сохранения образа без вопросов.
    bool startSave();

    QString sourceIid() const;
    QStringList selectedPartitions() const;
    void setPartitionSelected(const QString &key, bool selected);
    QStringList targetIids() const;
    // Отмеченные цели без ошибки анализа: по ним строится план и идёт запуск (недоступные пропускаются).
    QStringList plannedTargetIids() const;
    QJsonObject selectionBody() const;
    QJsonObject optionsBody() const;
    QHash<QString, QHash<QString, QString>> pins() const { return m_pins; }
    // Правка ячейки плана: выбор действия или точки подключения строки key цели iid.
    void setPin(const QString &iid, const QString &key, const QString &value);
    // Тот же выбор строки у всех целей, где он возможен; число целей.
    int applyChoiceToAll(const QString &iid, const QString &key);
    void showPlanFor(const QString &iid);
    QString planTargetIid() const { return m_planIid; }
    // Пункты выбора действия строки плана (для ячейки).
    QList<CloneChoice> choicesFor(const QString &iid, const QString &key) const;

    bool isRunning() const { return m_running; }
    QString runId() const { return m_runId; }
    QString runAction() const { return m_runAction; }
    // Анализ хостов: role - source или targets.
    bool startInspect(const QStringList &iids, const QString &role);
    // dry_run или clone без вопросов (их задают кнопки).
    bool startRun(const QString &action);
    void requestPlan();

signals:
    // Сменились шаг или состояние кнопок «Назад», «Далее», «Закрыть».
    void navigationChanged();

public slots:
    void reject() override;

protected:
    void closeEvent(QCloseEvent *event) override;

private:
    QWidget *buildSourcePage();
    QWidget *buildTargetsPage();
    QWidget *buildOptionsPage();
    QWidget *buildRunPage();
    void buildTargetColumns();
    void restoreState();
    void saveState();
    bool confirmClose();
    void updateNavigation();
    void sourceChanged();
    void sourceModeChanged();
    void openImage(const QString &path = {});
    void checkSaveFile();
    void suggestSaveFile();
    static QString withImageSuffix(const QString &path);
    void refreshSource();
    void updateSourceSelection();
    void refreshTargets();
    void refreshPlanView();
    void refreshPlanBars(const QString &currentKey);
    void refreshSummary();
    // Режим «Выполнить»: что доступно на шагах плана и параметров.
    void applyRunMode();
    void setTargetStatus(const QString &iid, int part, const QString &text, const QString &toolTip = {}, bool error = false);
    // Состояние цели в дереве: монитор темы (default, online, offline), отметка и строки подсказки.
    void describeTarget(const QString &iid, QString *monitor, int *badge, QStringList *lines, bool *error) const;
    QPair<QString, QIcon> targetIcon(const QString &iid);
    void updateTargetHost(const QString &iid, bool icons = true);
    void applyHostEvent(const QJsonObject &item);
    void applyRunItem(const QJsonObject &item);
    void onFinished(const QJsonObject &data);
    void setRunning(bool running);
    void abortRun();
    void cloneClicked();
    void buildRunTree();
    void updateRunTotals();
    void showPlanMenu(const QPoint &pos);
    QString hostName(const QString &iid) const;

    CoreConnection *m_connection;
    QSettings *m_settings = nullptr;
    QStackedWidget *m_stack = nullptr;
    QPushButton *m_back = nullptr;
    QPushButton *m_next = nullptr;
    QPushButton *m_close = nullptr;
    QLabel *m_status = nullptr;

    QSplitter *m_sourceSplitter = nullptr;
    DeviceTreeView *m_sourceTree = nullptr;
    QLineEdit *m_sourceSearch = nullptr;
    QLabel *m_sourceTitle = nullptr;
    QPushButton *m_refresh = nullptr;
    PartitionBarWidget *m_sourceBar = nullptr;
    QTreeWidget *m_parts = nullptr;
    HintLabel *m_sourceHint = nullptr;
    QTimer *m_sourceTimer = nullptr;
    QWidget *m_sourceLeft = nullptr;
    HintLabel *m_sourceIntro = nullptr;
    QLabel *m_fromLabel = nullptr;
    QLabel *m_toLabel = nullptr;
    QRadioButton *m_fromHost = nullptr;
    QRadioButton *m_fromImage = nullptr;
    QLineEdit *m_imagePath = nullptr;
    QPushButton *m_openImage = nullptr;
    QRadioButton *m_toTargets = nullptr;
    QRadioButton *m_toImage = nullptr;
    QWidget *m_saveRow = nullptr;
    QLineEdit *m_savePath = nullptr;
    QString m_saveAuto;  // имя файла, предложенное мастером (введённое вручную не заменяется)
    QPushButton *m_browseSave = nullptr;
    HintLabel *m_saveHint = nullptr;
    QTimer *m_saveTimer = nullptr;
    QString m_imageId;
    bool m_saveFileOk = false;
    int m_saveCheckSeq = 0;

    QSplitter *m_targetSplitter = nullptr;
    DeviceTreeView *m_targetTree = nullptr;
    QLineEdit *m_targetSearch = nullptr;
    QPushButton *m_analyze = nullptr;
    QLabel *m_planTitle = nullptr;
    PartitionBarWidget *m_currentBar = nullptr;
    PartitionBarWidget *m_planBar = nullptr;
    QTreeView *m_planView = nullptr;
    QStandardItemModel *m_planModel = nullptr;
    QTimer *m_planTimer = nullptr;

    QRadioButton *m_relay = nullptr;
    QRadioButton *m_direct = nullptr;
    QCheckBox *m_compress = nullptr;
    QSlider *m_parallel = nullptr;
    QLabel *m_parallelValue = nullptr;
    QCheckBox *m_screen = nullptr;
    QWidget *m_pathGroup = nullptr;
    QWidget *m_targetOptions = nullptr;
    QLabel *m_compressHint = nullptr;
    QTextBrowser *m_summary = nullptr;
    QCheckBox *m_confirm = nullptr;
    QCheckBox *m_reboot = nullptr;
    QComboBox *m_runMode = nullptr;
    QWidget *m_diskRow = nullptr;
    QComboBox *m_targetDisk = nullptr;
    QComboBox *m_align = nullptr;
    QString m_wholeDisk;
    QHash<QString, QString> m_diskTargets;  // iid цели -> диск цели (диск целиком)
    bool m_diskSyncing = false;
    HintLabel *m_runModeHint = nullptr;
    QPushButton *m_dryRun = nullptr;

    QSplitter *m_runSplitter = nullptr;
    FlowAnimator *m_animator = nullptr;
    FlowProgressBar *m_runProgress = nullptr;
    QLabel *m_runStatus = nullptr;
    QTreeWidget *m_runTree = nullptr;
    QPlainTextEdit *m_log = nullptr;
    QPushButton *m_abort = nullptr;

    QHash<QString, QString> m_targetPhase;  // ход анализа цели: «В очереди» или этап
    QHash<QString, QIcon> m_badgeIcons;
    QHash<QString, CloneInspect> m_inspects;
    QHash<QString, QString> m_inspectErrors;
    QHash<QString, QString> m_names;
    QHash<QString, bool> m_selected;  // ключ раздела -> swap
    QString m_shownSource;
    ClonePlan m_plan;
    QString m_planError;
    int m_planSeq = 0;
    QString m_planIid;
    QHash<QString, QHash<QString, QString>> m_pins;
    bool m_planSyncing = false;

    QString m_runId;
    QString m_runAction;
    QString m_inspectRole;
    bool m_running = false;
    bool m_finished = false;
    bool m_closing = false;
    bool m_embedded = false;
    bool m_closeAllowed = true;
    Variant m_variant = AnyVariant;
    QHash<QString, QTreeWidgetItem *> m_runItems;
    QHash<QString, QHash<QString, QTreeWidgetItem *>> m_runParts;
    QHash<QString, QJsonObject> m_runStates;
};

} // namespace dno
