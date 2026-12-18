#pragma once

// «Восстановить из образа» редактора разделов. Два варианта (поле «Восстановить»):
// - раздел образа .dnoimg (сохранённого клонированием) на выбранный раздел хоста или в выбранное
//   свободное место: окно открывает образ (POST /clone/images/open), даёт выбрать раздел образа и способ
//   (заменить раздел, дописать файлы в его ФС или создать раздел в свободном месте) и проверяет выбор
//   планом клонирования (POST /clone/plan, одна цель, выбор закреплён pins): пункты способа - варианты
//   плана для этой цели, недоступный - с причиной;
// - диск образа целиком на диск хоста (план с disk {image, target}): прежние разделы диска удаляются,
//   таблица и разделы - как в образе (места, номера, типы, UUID).
// Полосы «Сейчас» и «После восстановления» показывают диск хоста до и после по ответу плана. У диска целиком
// таблица «что и куда» (раздел образа, раздел хоста, место, размер) правится: флажок - восстанавливать ли
// раздел (снятый создаётся пустым, disk.skip), размер - полем или краем раздела на полосе «После» (disk.sizes, от
// данных раздела до места диска; «Лишнее место» раздаёт остальное, его смена сбрасывает размеры).
// Диск занят (подключённые разделы) и других причин нет (disk.recovery плана): восстановление выполняет задание
// DNO Recovery (viaRecovery, recoveryRestore - поле restore запуска recovery_job редактора).
// Запуск - клонирование из образа (runBody), его ведёт редактор.

#include "ui/tools/clonemodel.h"

#include <QDialog>
#include <QHash>
#include <QJsonObject>
#include <QSet>
#include <QString>

class QCheckBox;
class QTableWidget;
class QTableWidgetItem;
class QTimer;
class QFormLayout;
class QComboBox;
class QLabel;
class QLineEdit;
class QPushButton;

namespace dno {

class CoreConnection;
class HintLabel;

class RestoreImageDialog : public QDialog
{
    Q_OBJECT

public:
    struct Target {
        QString iid;
        QString host;     // имя хоста для текстов
        QString device;   // раздел хоста; пусто - свободное место
        QString disk;
        qint64 start = 0;
        qint64 size = 0;
        QString fstype;
        QString label;
        QString mount;    // точка из /etc/fstab
        QString text;     // цель словами
        bool wholeDisk = false;   // выбран диск: восстанавливается диск образа целиком
        QJsonObject inspect;      // анализ разметки хоста (полосы «Сейчас» и «После»)
    };

    RestoreImageDialog(CoreConnection *connection, const Target &target, const QString &imageDir,
                       QWidget *parent = nullptr);

    // Открыть файл образа; пусто - окно выбора файла.
    void openImage(const QString &path = {});
    // Ответ ядра на открытие образа и на план (тесты задают их без ядра).
    void applyImage(const QJsonObject &summary);
    void applyPlan(const QJsonObject &plan);

    // План подтвердил выбор: можно восстанавливать.
    bool isReady() const { return m_ready; }
    // Тело запуска клонирования из образа без run_id.
    QJsonObject runBody() const;
    QString confirmText() const;
    QString imageDir() const { return m_imageDir; }
    QString imageId() const { return m_imageId; }
    QString choice() const { return m_choice; }

    // Восстановление диска образа целиком (иначе - одного раздела).
    bool wholeDisk() const { return m_wholeDisk; }
    void setWholeDisk(bool whole);
    QJsonObject diskPlan() const { return m_disk; }
    // Диск занят на работающей системе: восстановление - заданием DNO Recovery.
    bool viaRecovery() const { return m_viaRecovery; }
    // Поле restore задания DNO Recovery: {image: файл образа, disk: {image, target, align, sizes, skip}}.
    QJsonObject recoveryRestore() const;
    // Таблица «что и куда» диска целиком и её правка (тесты).
    QTableWidget *layoutTable() const { return m_table; }
    void setPartitionSize(const QString &key, qint64 bytes);
    void setPartitionSkipped(const QString &key, bool skipped);
    QHash<QString, qint64> partitionSizes() const { return m_sizes; }

    QComboBox *modeBox() const { return m_mode; }
    QComboBox *partitionBox() const { return m_partition; }
    PartitionBarWidget *beforeBar() const { return m_before; }
    PartitionBarWidget *afterBar() const { return m_after; }
    QComboBox *methodBox() const { return m_method; }
    // Что делать с лишним местом, если диск назначения больше диска образа (keep, last, spread).
    QComboBox *alignBox() const { return m_align; }
    QCheckBox *rebootBox() const { return m_reboot; }
    QPushButton *restoreButton() const { return m_restore; }
    HintLabel *hint() const { return m_hint; }

public slots:
    void accept() override;

private:
    void fillChoices();
    void updateBars();
    CloneInspect targetDisk() const;
    void requestPlan();
    bool relevant(const QString &value) const;
    void setNotReady(const QString &reason);
    void fillLayoutTable();
    QJsonObject diskBody() const;
    void schedulePlan();
    void onLayoutItemChanged(QTableWidgetItem *item);

    CoreConnection *m_connection;
    Target m_target;
    QString m_imageDir;
    QString m_imageId;
    QString m_imageName;
    QString m_choice;      // выбор, закреплённый в плане
    QString m_sentChoice;  // выбор последнего запроса плана
    QString m_planHash;
    QJsonObject m_row;
    QJsonObject m_summary;  // ответ открытия образа
    QJsonObject m_disk;     // сведения плана о диске целиком
    ClonePlan m_plan;
    bool m_wholeDisk = false;
    int m_planSeq = 0;
    bool m_ready = false;
    bool m_syncing = false;
    bool m_viaRecovery = false;
    QHash<QString, qint64> m_sizes;  // размеры разделов вручную: ключ раздела образа - байты
    QSet<QString> m_skip;            // разделы образа, которые не восстанавливаются

    QLineEdit *m_path = nullptr;
    QFormLayout *m_form = nullptr;
    QComboBox *m_mode = nullptr;
    QComboBox *m_partition = nullptr;
    PartitionBarWidget *m_before = nullptr;
    PartitionBarWidget *m_after = nullptr;
    QLabel *m_targetText = nullptr;
    QComboBox *m_method = nullptr;
    QComboBox *m_align = nullptr;
    QCheckBox *m_reboot = nullptr;
    HintLabel *m_hint = nullptr;
    QPushButton *m_restore = nullptr;
    QTableWidget *m_table = nullptr;
    QLabel *m_tableTitle = nullptr;
    QPushButton *m_resetSizes = nullptr;
    QTimer *m_planTimer = nullptr;
};

} // namespace dno
