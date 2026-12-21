#pragma once

// Данные «Клонирования разделов»: разбор анализа разметки хоста и плана раскладки (ответы ядра
// /clone/runs и /clone/plan), подписи и полосы разметки для окна.

#include "ui/tools/partitionbar.h"

#include <QDateTime>
#include <QHash>
#include <QJsonObject>
#include <QList>
#include <QPair>
#include <QSet>
#include <QString>
#include <QStringList>

namespace dno {

struct ClonePartition {
    QString key;
    QString path;
    QString fstype;
    QString label;
    QString partlabel;
    QString method;  // snapshot, live, mounted-ro, ro-mount, image; у образа - file
    QString reason;
    QString role;    // system, efi, data
    QStringList mountpoints;
    QStringList warnings;
    QStringList users;     // программы, которые работают на разделе (отключаемом на лету)
    QStringList sessions;  // их пользователи
    QString fstabMount;
    qint64 start = 0;
    qint64 size = 0;
    qint64 used = -1;
    int number = 0;
    bool available = false;
    bool swap = false;
    bool system = false;
    bool extended = false;
    bool logical = false;
};

struct CloneDisk {
    QString path;
    QString model;
    QString table;  // gpt, dos, none
    QString reason;
    qint64 size = 0;
    bool usable = true;
    bool newTable = false;
    bool whole = false;  // диск образа сохранён целиком (его можно перенести целиком)
    QList<ClonePartition> partitions;
    QList<QPair<qint64, qint64>> free;  // начало, размер
};

struct CloneInspect {
    bool valid = false;
    QString hostname;
    QList<CloneDisk> disks;
    QStringList warnings;

    const ClonePartition *partition(const QString &key) const;
    qint64 freeBytes() const;
};

struct CloneChoice {
    QString value;
    QString text;
    QString reason;
    QString stage;
    bool enabled = true;
};

struct ClonePlanRow {
    QString key;
    QString kind;  // fs, swap
    QString fstype;
    QString label;
    QString action;  // replace, free, shrink, merge, skip, none
    QString choice;
    QString device;
    QString disk;
    QString mount;
    QString targetMount;  // точка заменяемого раздела цели
    QString targetFstype;  // ФС раздела цели, куда копируются файлы (merge)
    QString reason;
    QString shrink;
    QStringList shrinkUnmount;  // точки, от которых сжимаемый раздел отключится
    QStringList warnings;
    qint64 minSize = 0;
    qint64 desired = 0;
    qint64 start = 0;
    qint64 size = 0;
    qint64 shrinkTo = 0;
    bool swap = false;
    bool newTable = false;
    bool image = false;  // копия образом раздела целиком
    QList<CloneChoice> choices;

    bool active() const;
};

struct ClonePlanTarget {
    QString iid;
    QString reason;
    int okRows = 0;
    QList<ClonePlanRow> rows;
    // Диск целиком: диск цели (новая таблица, прежние разделы удаляются), они же и предупреждения плана диска.
    QString wholeDisk;
    QStringList diskRemove;
    QStringList diskWarnings;
    bool diskRecovery = false;  // диск занят в системе: перенос возможен заданием DNO Recovery
};

struct ClonePlan {
    QString hash;
    QList<ClonePlanTarget> targets;

    const ClonePlanTarget *target(const QString &iid) const;
};

CloneInspect parseCloneInspect(const QJsonObject &data);
ClonePlan parseClonePlan(const QJsonObject &data);

QString cloneSizeText(qint64 bytes);
// Способ чтения раздела источника словами.
QString cloneMethodText(const QString &method);
// Действие строки плана словами (без выбора в ячейке).
QString cloneActionText(const ClonePlanRow &row);
// Состояние хоста или раздела хода словами.
QString cloneStateText(const QString &state);
// Имя устройства без /dev/.
QString cloneShortName(const QString &path);
// Перечень имён для подсказки: первые limit через запятую и «и ещё N» (на сеансе KDE процессов
// десятки, полный список растягивал подсказку на весь экран).
QString cloneNamesText(const QStringList &names, int limit = 6);

// Раздел в имени файла образа.
struct CloneImagePart {
    QString path;
    QString fstype;
    QString label;
    QString mount;  // точка подключения (или строки fstab)
};
// Имя файла образа: «хост_разделы_дата_время.dnoimg», раздел - устройство и назначение
// (pc1_sda3-home_2026-12-09_15-03.dnoimg); больше трёх разделов - первые три и «+N».
// Символы, недопустимые в именах файлов Windows и Linux, заменяются дефисом.
QString cloneImageFileName(const QString &host, const QList<CloneImagePart> &parts, const QDateTime &when);
// Назначение раздела для имени: root, home, efi, boot, swap, последняя часть точки или метка.
QString cloneImagePartTag(const CloneImagePart &part);

// Полосы источника: selected - ключи выбранных разделов.
QList<PartitionDisk> cloneSourceBars(const CloneInspect &inspect, const QSet<QString> &selected);
// Полосы цели с планом (что будет после переноса): новые разделы, заменяемые, освобождаемое сжатием место.
QList<PartitionDisk> clonePlanBars(const CloneInspect &inspect, const ClonePlanTarget *plan, const QString &currentKey = {});
// Полосы цели как сейчас; разделы, которые план заменит или уменьшит, отмечены.
QList<PartitionDisk> cloneCurrentBars(const CloneInspect &inspect, const ClonePlanTarget *plan, const QString &currentKey = {});

} // namespace dno
