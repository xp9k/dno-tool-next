"""Редактор разделов: проверка очереди операций на анализе хоста и разметка после неё.

Окно присылает операции по порядку: table, create, delete, resize, format, label, uuid, check, name,
type, flags. simulate() применяет их к копии анализа хоста (inspect скрипта remote_clone.py): каждая
проверяется на разметке после предыдущих. Ответ - разметка «после» (диски, разделы, свободные места,
доступные действия с причинами), описание каждой операции и шаги для скрипта хоста (part-apply) с
ожидаемыми номером, началом и размером раздела: скрипт сверяет их перед каждым шагом.

Новый раздел очереди получает ключ "new:<id>" (id задаёт окно): на него могут ссылаться следующие
операции, номер раздела скрипт узнаёт при создании.
"""

from __future__ import annotations

import copy
import hashlib
import json
import re
from typing import Any

MIB = 1024 * 1024
GIB = 1024 * MIB
ALIGN = MIB
# Предел MBR: 2^32 секторов по 512 байт.
DOS_LIMIT = 2 ** 32 * 512
GPT_MAX = 128
NAME_MAX = 36
LIVE_BLOCKED = ("/", "/usr", "/var", "/tmp")
# Раздел EFI с DNO Recovery и заданием: задание его не трогает (на нём журнал и итог задания).
LOCKED_REASON = "На разделе DNO Recovery и задание: в задании его менять нельзя"
OFFLINE_MOUNT_REASON = "В задании DNO Recovery разделы не подключаются: переключите «Выполнить» на работающую систему"
ID_RE = re.compile(r"^[0-9A-Za-z_-]{1,32}$")
GUID_RE = re.compile(r"^[0-9A-Fa-f]{8}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{12}$")
HEX_RE = re.compile(r"^(0x)?[0-9A-Fa-f]{1,2}$")
OPS = ("table", "create", "delete", "resize", "format", "label", "uuid", "check", "name", "type", "flags", "move")
# Перенос папки системы на раздел: ФС с владельцами и правами Unix.
MOVE_FSTYPES = ("ext2", "ext3", "ext4", "xfs", "btrfs")
# Папки, которые нельзя вынести на отдельный раздел: без них система не загрузится или они не на диске.
MOVE_DENY = ("/", "/etc", "/usr", "/bin", "/sbin", "/lib", "/lib32", "/lib64", "/libx32", "/boot", "/efi", "/proc",
             "/sys", "/dev", "/run", "/tmp", "/mnt", "/media", "/lost+found", "/var/run", "/var/lock")
MOVE_POINT_RE = re.compile(r"^(/[A-Za-z0-9_][A-Za-z0-9._+-]*)+$")

# Возможности ФС: программа создания, метки (любая из), запись метки на смонтированной, увеличение,
# уменьшение (и можно ли на смонтированной), проверка, новый UUID, наименьший размер.
FS: dict[str, dict[str, Any]] = {
    "ext4": {"mkfs": ("mkfs_ext4",), "label": ("e2label", "tune2fs"), "label_max": 16, "label_mounted": True,
             "grow": ("resize2fs",), "grow_online": True, "shrink": ("resize2fs",), "shrink_online": False,
             "check": ("e2fsck",), "uuid": ("tune2fs",), "min": 8 * MIB, "reserve": 256 * MIB},
    "xfs": {"mkfs": ("mkfs_xfs",), "label": ("xfs_admin",), "label_max": 12, "label_mounted": False,
            "grow": ("xfs_growfs",), "grow_online": True, "shrink": (), "shrink_online": False,
            "check": ("xfs_repair",), "uuid": ("xfs_admin",), "min": 300 * MIB, "reserve": 0},
    "btrfs": {"mkfs": ("mkfs_btrfs",), "label": ("btrfs",), "label_max": 255, "label_mounted": True,
              "grow": ("btrfs",), "grow_online": True, "shrink": ("btrfs",), "shrink_online": True,
              "check": ("btrfs",), "uuid": ("btrfstune",), "min": 128 * MIB, "reserve": 512 * MIB},
    "vfat": {"mkfs": ("mkfs_vfat",), "label": ("fatlabel",), "label_max": 11, "label_mounted": False,
             "grow": (), "grow_online": False, "shrink": (), "shrink_online": False,
             "check": ("fsck_vfat",), "uuid": (), "min": 2 * MIB, "reserve": 0},
    "ntfs": {"mkfs": ("mkfs_ntfs",), "label": ("ntfslabel",), "label_max": 128, "label_mounted": False,
             "grow": ("ntfsresize",), "grow_online": False, "shrink": ("ntfsresize",), "shrink_online": False,
             "check": ("ntfsfix",), "uuid": ("ntfslabel",), "min": 2 * MIB, "reserve": 256 * MIB},
    "exfat": {"mkfs": ("mkfs_exfat",), "label": ("exfatlabel",), "label_max": 15, "label_mounted": False,
              "grow": (), "grow_online": False, "shrink": (), "shrink_online": False,
              "check": ("fsck_exfat",), "uuid": (), "min": 2 * MIB, "reserve": 0},
    "swap": {"mkfs": ("mkswap",), "label": ("swaplabel",), "label_max": 15, "label_mounted": False,
             "grow": ("mkswap",), "grow_online": False, "shrink": ("mkswap",), "shrink_online": False,
             "check": (), "uuid": ("swaplabel",), "min": 1 * MIB, "reserve": 0},
}
FS["ext3"] = dict(FS["ext4"], mkfs=("mkfs_ext3",))
FS["ext2"] = dict(FS["ext4"], mkfs=("mkfs_ext2",))
# Порядок ФС в окне; пустая строка - раздел без ФС (подписи стираются).
FORMATS = ("ext4", "ext3", "ext2", "xfs", "btrfs", "vfat", "ntfs", "exfat", "swap", "")

# Типы разделов: ключ -> (значение sfdisk, подпись).
GPT_TYPES: dict[str, tuple[str, str]] = {
    "linux": ("0FC63DAF-8483-4772-8E79-3D69D8477DE4", "Данные Linux"),
    "root": ("4F68BCE3-E8CD-4DB1-96E7-FBCAF984B709", "Корень Linux x86-64 (/)"),
    "home": ("933AC7E1-2EB4-4F13-B844-0E14E2AEF915", "Домашние папки Linux (/home)"),
    "swap": ("0657FD6D-A4AB-43C4-84E5-0933C84B4F4F", "Подкачка Linux"),
    "efi": ("C12A7328-F81F-11D2-BA4B-00A0C93EC93B", "Системный раздел EFI"),
    "bios": ("21686148-6449-6E6F-744E-656564454649", "Загрузчик BIOS (bios_grub)"),
    "lvm": ("E6D6D379-F507-44C2-A23C-238F2A3DF928", "Linux LVM"),
    "raid": ("A19D880F-05FC-4D3B-A006-743F0F84911E", "Linux RAID"),
    "msdata": ("EBD0A0A2-B9E5-4433-87C0-68B6B72699C7", "Данные Microsoft (FAT, NTFS, exFAT)"),
    "msreserved": ("E3C9E316-0B5C-4DB8-817D-F92DF00215AE", "Зарезервировано Microsoft"),
}
DOS_TYPES: dict[str, tuple[str, str]] = {
    "linux": ("83", "Linux"),
    "swap": ("82", "Подкачка Linux"),
    "efi": ("ef", "EFI (FAT)"),
    "fat32": ("c", "W95 FAT32 (LBA)"),
    "ntfs": ("7", "NTFS, exFAT"),
    "lvm": ("8e", "Linux LVM"),
    "raid": ("fd", "Linux RAID"),
}
# Флаги: GPT - атрибуты раздела, MBR - признак загрузочного.
GPT_ATTRS: dict[str, tuple[str, str]] = {
    "required": ("RequiredPartition", "Обязательный для системы (RequiredPartition)"),
    "legacy_boot": ("LegacyBIOSBootable", "Загрузка BIOS (LegacyBIOSBootable)"),
    "no_automount": ("GUID:63", "Не подключать автоматически (GUID:63)"),
}
DOS_FLAGS: dict[str, str] = {"boot": "Загрузочный (boot)"}


class ModelError(Exception):
    """Операция невозможна на разметке, какой она будет к этому шагу."""


def size_text(value: int | None) -> str:
    if value is None:
        return "?"
    if value >= GIB:
        return ("%.1f ГиБ" % (value / GIB)).replace(".", ",")
    if value >= MIB:
        return "%d МиБ" % (value // MIB)
    return "%d КиБ" % max(1, value // 1024)


def partition_path(disk: str, number: int) -> str:
    base = disk.rstrip("/")
    return "%s%s%d" % (base, "p" if base[-1:].isdigit() else "", number)


def has_tool(tools: dict[str, Any], names) -> bool:
    return any(tools.get(name) for name in names)


def blocked(point: str) -> bool:
    return any(point == item or (item != "/" and point.startswith(item + "/")) for item in LIVE_BLOCKED)


def gpt_attr_keys(attrs: str) -> list[str]:
    values = {value for value in re.split(r"[\s,]+", attrs or "") if value}
    return [key for key, (value, _text) in GPT_ATTRS.items() if value in values]


def gpt_attrs_other(attrs: str) -> list[str]:
    known = {value for value, _text in GPT_ATTRS.values()}
    return [value for value in re.split(r"[\s,]+", attrs or "") if value and value not in known]


def type_name(table: str, value: str) -> str:
    types = GPT_TYPES if table == "gpt" else DOS_TYPES
    low = (value or "").lower().replace("0x", "")
    for _key, (code, text) in types.items():
        if code.lower() == low:
            return text
    return value or ""


def type_key(table: str, value: str) -> str:
    types = GPT_TYPES if table == "gpt" else DOS_TYPES
    low = (value or "").lower().replace("0x", "")
    for key, (code, _text) in types.items():
        if code.lower() == low:
            return key
    return ""


def default_type(fstype: str) -> str:
    if fstype == "swap":
        return "swap"
    if fstype in ("vfat", "ntfs", "exfat"):
        return "msdata"
    return "linux"


def resolve_type(table: str, value: Any) -> str:
    """Ключ типа ("linux", "efi", ...) или "raw:<GUID|код>" -> значение для sfdisk."""
    types = GPT_TYPES if table == "gpt" else DOS_TYPES
    text = str(value or "")
    if text.startswith("raw:"):
        raw = text[4:]
        if table == "gpt" and GUID_RE.match(raw):
            return raw.upper()
        if table != "gpt" and HEX_RE.match(raw):
            return raw.lower().replace("0x", "")
        raise ModelError("Неверный тип раздела: %s" % raw)
    if table == "dos" and text == "msdata":
        text = "fat32"
    if text not in types:
        raise ModelError("Неизвестный тип раздела: %s" % text)
    return types[text][0]


def fingerprint(inspect: dict[str, Any]) -> str:
    """Отпечаток разметки: всё, на что опираются операции (без занятости и программ на разделах)."""
    disks = []
    for disk in inspect.get("disks") or []:
        parts = []
        for part in disk.get("partitions") or []:
            parts.append([part.get(key) for key in (
                "path", "number", "start", "size", "fstype", "label", "uuid", "partuuid", "partlabel", "type",
                "attrs", "bootable", "swap_active", "holders", "extended")] + [sorted(part.get("mountpoints") or [])])
        disks.append([disk.get(key) for key in ("path", "size", "table", "table_id", "ro", "fstype", "holders")]
                     + [parts])
    text = json.dumps(disks, ensure_ascii=False, sort_keys=True, default=str)
    return hashlib.sha256(text.encode("utf-8")).hexdigest()[:32]


class Layout:
    """Разметка хоста по ходу очереди."""

    def __init__(self, inspect: dict[str, Any], offline: bool = False, locked: Any = ()) -> None:
        """offline - разметка, какой её увидит задание DNO Recovery: система не загружена, ни один раздел
        не подключён (прежние точки - was_mounted); locked - разделы (путь или PARTUUID), которые трогать
        нельзя (раздел EFI с DNO Recovery и заданием)."""
        self.tools: dict[str, Any] = dict(inspect.get("tools") or {})
        # Режим обслуживания: система не загружена, её папки можно переносить.
        self.agent = bool(inspect.get("agent")) or offline
        self.offline = offline
        self.locked = {str(item).lower() for item in locked or () if item}
        # Точки /etc/fstab, чьи разделы очередь уже удалила или отформатировала: точка -> что с ней сделано.
        # Перенос такой папки скопировал бы пустую папку точки подключения с корня, а не её данные.
        self.lost: dict[str, str] = {}
        self.disks: list[dict[str, Any]] = []
        for raw in inspect.get("disks") or []:
            disk = {
                "path": raw.get("path") or "", "model": raw.get("model") or "", "size": int(raw.get("size") or 0),
                "sector": int(raw.get("sector") or 512) or 512, "table": raw.get("table") or "none",
                "removable": bool(raw.get("removable")), "ro": bool(raw.get("ro")),
                "fstype": raw.get("fstype") or "", "holders": list(raw.get("holders") or []),
                "first_usable": int(raw.get("first_usable") or 0), "last_usable": int(raw.get("last_usable") or 0),
                "partitions": [],
            }
            for part in raw.get("partitions") or []:
                disk["partitions"].append(self._partition(disk, part))
            if offline:
                for part in disk["partitions"]:
                    part["was_mounted"] = part["mountpoints"] + (["[SWAP]"] if part["swap_active"] else [])
                    part.update(mountpoints=[], swap_active=False, users=[], sessions=[])
            self._sort(disk)
            self.disks.append(disk)

    @staticmethod
    def _partition(disk: dict[str, Any], raw: dict[str, Any]) -> dict[str, Any]:
        used = raw.get("used")
        return {
            "key": raw.get("key") or raw.get("path") or "", "path": raw.get("path") or "",
            "number": int(raw.get("number") or 0), "start": int(raw.get("start") or 0),
            "size": int(raw.get("size") or 0), "fstype": raw.get("fstype") or "", "label": raw.get("label") or "",
            "name": raw.get("partlabel") or "", "uuid": raw.get("uuid") or "", "partuuid": raw.get("partuuid") or "",
            "type": str(raw.get("type") or raw.get("parttype") or ""), "attrs": str(raw.get("attrs") or ""),
            "bootable": bool(raw.get("bootable")), "mountpoints": list(raw.get("mountpoints") or []),
            "swap_active": bool(raw.get("swap_active")), "holders": list(raw.get("holders") or []),
            "extended": bool(raw.get("extended")), "logical": bool(raw.get("logical")),
            "used": int(used) if isinstance(used, (int, float)) else None,
            "fstab_mount": raw.get("fstab_mount") or "", "role": raw.get("role") or "",
            "users": list(raw.get("users") or []), "sessions": list(raw.get("sessions") or []),
            "new": False, "pending": [], "was_mounted": [],
        }

    @staticmethod
    def _sort(disk: dict[str, Any]) -> None:
        disk["partitions"].sort(key=lambda p: (p["start"], p["number"]))

    # ------------------------------------------------------------------ поиск

    def disk(self, path: Any) -> dict[str, Any]:
        for disk in self.disks:
            if disk["path"] == path:
                return disk
        raise ModelError("Диска %s нет" % path)

    def find(self, key: Any) -> tuple[dict[str, Any], dict[str, Any]]:
        for disk in self.disks:
            for part in disk["partitions"]:
                if part["key"] == key:
                    return disk, part
        raise ModelError("Раздела %s нет (удалён раньше в очереди или после анализа)" % key)

    # ------------------------------------------------------------------ границы

    @staticmethod
    def bounds(disk: dict[str, Any]) -> tuple[int, int]:
        """Первый и последний байт, доступные разделам, с выравниванием 1 МиБ."""
        size = disk["size"]
        first = max(ALIGN, disk["first_usable"])
        first = (first + ALIGN - 1) // ALIGN * ALIGN
        if disk["table"] == "gpt" or disk["table"] == "none":
            last = disk["last_usable"] or (size - 34 * disk["sector"])
        else:
            last = min(size, DOS_LIMIT)
        last = last // ALIGN * ALIGN
        return first, max(first, last)

    @staticmethod
    def top_level(disk: dict[str, Any]) -> list[dict[str, Any]]:
        """Разделы верхнего уровня (у MBR логические лежат внутри расширенного)."""
        return [p for p in disk["partitions"] if not p["logical"]]

    def span(self, disk: dict[str, Any], part: dict[str, Any]) -> tuple[int, int]:
        """Место, в котором раздел можно двигать и растягивать: от конца соседа слева до начала соседа справа."""
        first, last = self.bounds(disk)
        low, high = first, last
        for other in self.top_level(disk):
            if other is part:
                continue
            end = other["start"] + other["size"]
            if end <= part["start"]:
                low = max(low, end)
            elif other["start"] >= part["start"] + part["size"]:
                high = min(high, other["start"])
        low = (low + ALIGN - 1) // ALIGN * ALIGN
        return min(low, part["start"]), max(high, part["start"] + part["size"])

    def free(self, disk: dict[str, Any]) -> list[dict[str, int]]:
        """Свободные места диска не меньше 1 МиБ (выровненные).

        Пустой диск без таблицы - свободное место во весь диск (разделы в нём создаются после таблицы);
        диск, занятый целиком (ФС, LVM, RAID), свободного места не имеет."""
        if disk["table"] == "none" and (disk["fstype"] or disk["holders"] or disk["partitions"]):
            return []
        first, last = self.bounds(disk)
        regions = []
        cursor = first
        for part in sorted(self.top_level(disk), key=lambda p: p["start"]):
            if part["start"] > cursor:
                end = part["start"] // ALIGN * ALIGN
                if end - cursor >= ALIGN:
                    regions.append({"start": cursor, "size": end - cursor})
            end = part["start"] + part["size"]
            cursor = max(cursor, (end + ALIGN - 1) // ALIGN * ALIGN)
        if last - cursor >= ALIGN:
            regions.append({"start": cursor, "size": last - cursor})
        return regions

    # ------------------------------------------------------------------ свойства

    @staticmethod
    def mounted(part: dict[str, Any]) -> bool:
        return bool(part["mountpoints"])

    @staticmethod
    def releasable(part: dict[str, Any]) -> bool:
        """Смонтированный раздел, который хост сам отключит на время операции и подключит обратно.

        Системные точки (LIVE_BLOCKED) на работающей системе не отключаются: для них - режим обслуживания.
        """
        return (bool(part["mountpoints"]) and not part["swap_active"] and not part["holders"] and not part["new"]
                and not any(blocked(point) for point in part["mountpoints"]))

    def is_locked(self, part: dict[str, Any]) -> bool:
        return bool(self.locked) and not part["new"] and (
            part["key"].lower() in self.locked or (part["partuuid"] or "").lower() in self.locked)

    def busy_reason(self, part: dict[str, Any], strict: bool = False) -> str:
        """Почему с разделом нельзя работать; strict - смонтированный раздел тоже занят (новая таблица)."""
        if self.is_locked(part):
            return LOCKED_REASON
        if part["mountpoints"]:
            system = [point for point in part["mountpoints"] if blocked(point)]
            if system and not self.agent:
                return ("Раздел смонтирован в %s: на работающей системе эту точку не отключить, "
                        "изменения - в режиме обслуживания" % ", ".join(system))
            if strict or not self.releasable(part):
                return "Раздел смонтирован (%s): сначала отключите его" % ", ".join(part["mountpoints"])
        if part["swap_active"]:
            return "Подкачка на разделе включена: сначала отключите её"
        if part["holders"]:
            return "Раздел используется (LVM, RAID или device-mapper)"
        return ""

    def disk_reason(self, disk: dict[str, Any]) -> str:
        if disk["ro"]:
            return "Диск только для чтения"
        if disk["table"] not in ("gpt", "dos", "none"):
            return "Таблица разделов %s не поддерживается" % disk["table"]
        return ""

    def min_size(self, part: dict[str, Any]) -> int | None:
        """Наименьший размер раздела по занятому месту ФС; None - занятость неизвестна."""
        fstype = part["fstype"]
        if not fstype:
            return ALIGN
        info = FS.get(fstype)
        if info is None:
            return None
        if fstype == "swap":
            return info["min"]
        used = part["used"]
        if used is None:
            return None
        value = max(info["min"], used + max(used // 10, info["reserve"]))
        value = (value + ALIGN - 1) // ALIGN * ALIGN
        return min(value, part["size"])

    def resize_info(self, disk: dict[str, Any], part: dict[str, Any]) -> tuple[str, dict[str, Any]]:
        """Причина, по которой размер и место не меняются, и границы изменения."""
        if self.is_locked(part):
            return LOCKED_REASON, {}
        fstype = part["fstype"]
        info = FS.get(fstype)
        if part["extended"] or part["logical"]:
            return "Расширенный и логические разделы не изменяются", {}
        if part["holders"]:
            return "Раздел используется (LVM, RAID или device-mapper)", {}
        if part["swap_active"]:
            return "Подкачка на разделе включена: сначала отключите её", {}
        mounted = self.mounted(part)
        free = not self.busy_reason(part)
        # Раздел, который хост отключит на время операции, меняется так же, как отключённый.
        offline = not mounted or free
        move = free and bool(self.tools.get("sfdisk_move"))
        if fstype and info is None:
            grow = shrink = False
        elif not fstype:
            grow = shrink = True
        else:
            grow = has_tool(self.tools, info["grow"]) and (offline or info["grow_online"])
            shrink = has_tool(self.tools, info["shrink"]) and (offline or info["shrink_online"])
        minimum = self.min_size(part) if shrink else None
        if minimum is None:
            shrink = False
            minimum = part["size"]
        low, high = self.span(disk, part)
        details = {"min_start": low, "max_end": high, "min_size": minimum,
                   "max_size": (high - low) if (grow and move) else (high - part["start"]) if grow else part["size"],
                   "move": move, "grow": grow, "shrink": shrink}
        if not (move or grow or shrink):
            if mounted:
                return (self.busy_reason(part)
                        or "Раздел смонтирован (%s): сначала отключите его" % ", ".join(part["mountpoints"])), details
            if fstype and info is None:
                return "ФС %s не изменяется, а перемещать данные sfdisk хоста не умеет" % fstype, details
            return "Нет программ для изменения ФС %s на хосте" % fstype, details
        return "", details

    def actions(self, disk: dict[str, Any], part: dict[str, Any]) -> dict[str, Any]:
        """Доступные действия с разделом: пустая строка - можно, иначе причина."""
        tools = self.tools
        fstype = part["fstype"]
        info = FS.get(fstype)
        busy = self.busy_reason(part)
        disk_reason = self.disk_reason(disk)
        table = disk["table"]
        result: dict[str, Any] = {}

        def set_(name: str, reason: str) -> None:
            result[name] = disk_reason or reason

        if self.is_locked(part):
            for name in ("delete", "format", "resize", "label", "uuid", "check", "name", "type", "flags", "move",
                         "mount", "unmount"):
                set_(name, LOCKED_REASON)
            result["resize_info"] = {}
            return result
        logicals = part["extended"] and any(p["logical"] for p in disk["partitions"])
        set_("delete", busy or ("Сначала удалите логические разделы" if logicals else ""))
        set_("format", busy or ("Расширенный раздел не форматируется" if part["extended"] else ""))
        reason, details = self.resize_info(disk, part)
        set_("resize", reason)
        result["resize_info"] = details
        if info is None or not has_tool(tools, info["label"]):
            set_("label", "У ФС %s метку изменить нельзя" % (fstype or "без имени") if info is None
                 else "Нет программы для метки %s на хосте" % fstype)
        elif part["swap_active"]:
            set_("label", "Подкачка на разделе включена: сначала отключите её")
        elif self.mounted(part) and not info["label_mounted"] and busy:
            set_("label", busy)
        else:
            set_("label", "")
        if info is None or not has_tool(tools, info["uuid"]):
            set_("uuid", "У ФС %s UUID не меняется" % (fstype or "без имени"))
        else:
            set_("uuid", busy)
        if info is None or not has_tool(tools, info["check"]):
            set_("check", "ФС %s не проверяется" % (fstype or "без имени"))
        else:
            set_("check", busy)
        set_("name", "" if table == "gpt" else "Имя раздела есть только у таблицы GPT")
        set_("type", "Тип расширенного раздела не меняется" if part["extended"] else "")
        set_("flags", "Флаги расширенного раздела не меняются" if part["extended"] else "")
        set_("move", self.move_reason(part))
        if part["new"]:
            set_("mount", "Раздел ещё не создан")
            set_("unmount", "Раздел ещё не создан")
        else:
            if part["mountpoints"] or part["swap_active"]:
                set_("mount", "Раздел уже подключён")
            elif part["holders"] or part["extended"]:
                set_("mount", "Раздел используется (LVM, RAID или device-mapper)")
            elif not fstype or (info is None and fstype in ("LVM2_member", "linux_raid_member", "crypto_LUKS")):
                set_("mount", "На разделе нет файловой системы, которую можно подключить")
            else:
                set_("mount", "")
            if part["swap_active"]:
                set_("unmount", "")
            elif not part["mountpoints"]:
                set_("unmount", "Раздел не подключён")
            elif any(blocked(point) for point in part["mountpoints"]):
                set_("unmount", "Точку %s нельзя отключить на работающей системе" % ", ".join(
                    p for p in part["mountpoints"] if blocked(p)))
            else:
                set_("unmount", "")
        if self.offline:
            set_("mount", OFFLINE_MOUNT_REASON)
            set_("unmount", OFFLINE_MOUNT_REASON)
        return result

    def move_reason(self, part: dict[str, Any]) -> str:
        """Почему на раздел нельзя перенести папку системы (пусто - можно)."""
        if not self.agent:
            return ("Перенос папки - в режиме обслуживания: на работающей системе файлы меняются "
                    "во время копирования")
        if part["extended"] or part["holders"]:
            return "Раздел используется (LVM, RAID или расширенный раздел)"
        if part["fstype"] not in MOVE_FSTYPES:
            return "Нужна ФС %s (сейчас %s)" % (", ".join(MOVE_FSTYPES), part["fstype"] or "нет")
        if self.mounted(part):
            return "Раздел подключён"
        if part["fstab_mount"]:
            return "Раздел уже подключается в %s по /etc/fstab" % part["fstab_mount"]
        return ""

    # ------------------------------------------------------------------ ответ

    def export(self) -> list[dict[str, Any]]:
        disks = []
        for disk in self.disks:
            reason = self.disk_reason(disk)
            whole = ""
            if disk["fstype"] or disk["holders"]:
                whole = "Диск используется целиком (%s)" % (disk["fstype"] or ", ".join(disk["holders"]))
            busy = [p["path"] for p in disk["partitions"] if self.busy_reason(p, strict=True)]
            table_reason = reason or whole or (("Используются разделы: " + ", ".join(busy)) if busy else "")
            parts = []
            for part in disk["partitions"]:
                item = {key: value for key, value in part.items()}
                item["end"] = part["start"] + part["size"]
                item["type_name"] = type_name(disk["table"], part["type"])
                item["type_key"] = type_key(disk["table"], part["type"])
                item["flags"] = (gpt_attr_keys(part["attrs"]) if disk["table"] == "gpt"
                                 else ["boot"] if part["bootable"] else [])
                item["min_size"] = self.min_size(part)
                item["actions"] = self.actions(disk, part)
                parts.append(item)
            free = []
            for region in self.free(disk):
                free.append({"key": "free:%s:%d" % (disk["path"], region["start"]), "start": region["start"],
                             "size": region["size"],
                             "create": reason or ("Сначала создайте таблицу разделов" if disk["table"] == "none"
                                                  else self.create_reason(disk))})
            first, last = self.bounds(disk)
            disks.append({key: disk[key] for key in ("path", "model", "size", "sector", "table", "removable", "ro",
                                                       "fstype", "holders")}
                         | {"partitions": parts, "free": free, "first": first, "last": last,
                            "table_reason": table_reason, "reason": reason})
        return disks

    def create_reason(self, disk: dict[str, Any]) -> str:
        top = self.top_level(disk)
        if disk["table"] == "dos" and len(top) >= 4:
            return "В таблице MBR уже 4 основных раздела"
        if disk["table"] == "gpt" and len(disk["partitions"]) >= GPT_MAX:
            return "В таблице GPT уже %d разделов" % GPT_MAX
        return ""

    def next_number(self, disk: dict[str, Any]) -> int:
        used = {p["number"] for p in disk["partitions"]}
        limit = 4 if disk["table"] == "dos" else GPT_MAX
        for number in range(1, limit + 1):
            if number not in used:
                return number
        raise ModelError(self.create_reason(disk) or "Нет свободного номера раздела")


# ---------------------------------------------------------------------- операции


def _int(value: Any, name: str) -> int:
    if type(value) is not int or value < 0:
        raise ModelError("%s - целое число байт" % name)
    return value


def _text(value: Any, name: str, limit: int) -> str:
    if value is None:
        return ""
    if not isinstance(value, str) or len(value) > limit or "\n" in value:
        raise ModelError("%s - строка до %d символов" % (name, limit))
    return value


def _label(fstype: str, value: Any) -> str:
    info = FS.get(fstype)
    label = _text(value, "Метка", 255)
    if label and info and len(label.encode("utf-8")) > info["label_max"]:
        raise ModelError("Метка %s - не длиннее %d байт" % (fstype, info["label_max"]))
    if label and re.search(r"[\"'\\]", label):
        raise ModelError("Метка не может содержать кавычки и обратную косую черту")
    return label


def _need_fs_tool(layout: Layout, fstype: str) -> None:
    if fstype and not has_tool(layout.tools, FS[fstype]["mkfs"]):
        raise ModelError("На хосте нет программы создания ФС %s" % fstype)


def _fs_min(fstype: str, size: int) -> None:
    if fstype and size < FS[fstype]["min"]:
        raise ModelError("Для %s нужно не меньше %s" % (fstype, size_text(FS[fstype]["min"])))


def _need(actions: dict[str, Any], name: str) -> None:
    reason = actions.get(name)
    if reason:
        raise ModelError(reason)


def _ref(part: dict[str, Any]) -> dict[str, Any]:
    """Ссылка шага на раздел: путь или new:<id>, номер и ожидаемые границы."""
    return {"ref": part["key"], "number": None if part["new"] else part["number"], "start": part["start"],
            "size": part["size"], "fstype": part["fstype"], "device": part["path"]}


def _release(part: dict[str, Any], step: dict[str, Any], warnings: list[str], needed: bool = True,
             back: bool = True) -> None:
    """Смонтированный раздел шага хост отключает на время операции (step["release"] - его точки)."""
    if not needed or not part["mountpoints"]:
        return
    step["release"] = list(part["mountpoints"])
    points = ", ".join(part["mountpoints"])
    text = ("%s (%s) будет отключён на время операции и подключён обратно" if back
            else "%s (%s) будет отключён") % (part["path"], points)
    if part["sessions"]:
        text += "; сеансы пользователей на нём будут завершены: " + ", ".join(part["sessions"])
    elif part["users"]:
        text += "; программы на нём будут завершены: " + ", ".join(part["users"][:6])
    warnings.append(text)


def op_table(layout: Layout, op: dict[str, Any]):
    disk = layout.disk(op.get("disk"))
    label = op.get("label")
    if label not in ("gpt", "dos"):
        raise ModelError("Таблица - gpt или dos")
    reason = layout.disk_reason(disk)
    if reason:
        raise ModelError(reason)
    if disk["fstype"] or disk["holders"]:
        raise ModelError("Диск используется целиком (%s)" % (disk["fstype"] or ", ".join(disk["holders"])))
    busy = [p["path"] for p in disk["partitions"] if layout.busy_reason(p, strict=True)]
    if busy:
        raise ModelError("Используются разделы %s: сначала отключите их" % ", ".join(busy))
    if label == "dos" and disk["size"] > DOS_LIMIT:
        raise ModelError("MBR не поддерживает диски больше 2 ТиБ: выберите GPT")
    warnings = []
    if disk["partitions"]:
        warnings.append("Все разделы %s и данные на них будут потеряны" % disk["path"])
    disk["partitions"] = []
    disk["table"] = label
    disk["first_usable"] = disk["last_usable"] = 0
    text = "Новая таблица %s на %s" % ("GPT" if label == "gpt" else "MBR", disk["path"])
    return text, {"do": "table", "disk": disk["path"], "label": label}, warnings


def op_create(layout: Layout, op: dict[str, Any]):
    disk = layout.disk(op.get("disk"))
    ident = op.get("id")
    if not isinstance(ident, str) or not ID_RE.match(ident):
        raise ModelError("Номер нового раздела (id) - до 32 букв, цифр, «_» и «-»")
    key = "new:" + ident
    if any(p["key"] == key for d in layout.disks for p in d["partitions"]):
        raise ModelError("Раздел %s уже есть в очереди" % key)
    reason = layout.disk_reason(disk)
    if reason:
        raise ModelError(reason)
    if disk["table"] == "none":
        raise ModelError("На %s нет таблицы разделов: сначала создайте её" % disk["path"])
    reason = layout.create_reason(disk)
    if reason:
        raise ModelError(reason)
    start, size = _int(op.get("start"), "start"), _int(op.get("size"), "size")
    if size < ALIGN:
        raise ModelError("Раздел - не меньше 1 МиБ")
    if start % ALIGN:
        raise ModelError("Начало раздела должно быть кратно 1 МиБ")
    region = next((r for r in layout.free(disk) if r["start"] <= start and start + size <= r["start"] + r["size"]),
                  None)
    if region is None:
        raise ModelError("Место %s с %s на %s занято или выходит за диск" % (size_text(size), size_text(start),
                                                                          disk["path"]))
    if (start + size) % ALIGN and start + size != region["start"] + region["size"]:
        raise ModelError("Конец раздела должен быть кратен 1 МиБ")
    fstype = op.get("fstype") or ""
    if fstype not in FORMATS:
        raise ModelError("Неподдерживаемая ФС: %s" % fstype)
    _need_fs_tool(layout, fstype)
    _fs_min(fstype, size)
    label = _label(fstype, op.get("label"))
    if label and not fstype:
        raise ModelError("Метка задаётся только вместе с ФС")
    name = _text(op.get("name"), "Имя раздела", NAME_MAX)
    if name and disk["table"] != "gpt":
        raise ModelError("Имя раздела есть только у таблицы GPT")
    if re.search(r"[\"'\\,]", name):
        raise ModelError("Имя раздела не может содержать кавычки, запятую и обратную косую черту")
    kind = op.get("type") or default_type(fstype)
    code = resolve_type(disk["table"], kind)
    number = layout.next_number(disk)
    part = Layout._partition(disk, {"key": key, "path": partition_path(disk["path"], number), "number": number,
                                    "start": start, "size": size, "fstype": fstype, "label": label,
                                    "partlabel": name, "type": code, "used": 0 if fstype else None})
    part["new"] = True
    disk["partitions"].append(part)
    Layout._sort(disk)
    text = "Создать раздел %s (новый, %s, %s%s)" % (part["path"], size_text(size), fstype or "без ФС",
                                                   ", метка «%s»" % label if label else "")
    step = {"do": "create", "id": ident, "disk": disk["path"], "start": start, "size": size, "type": code,
            "name": name, "fstype": fstype, "label": label}
    return text, step, []


def op_delete(layout: Layout, op: dict[str, Any]):
    disk, part = layout.find(op.get("part"))
    _need(layout.actions(disk, part), "delete")
    warnings = []
    if part["fstab_mount"]:
        point = part["fstab_mount"]
        if part["fstype"] != "swap" and point.startswith("/"):
            warnings.append("Данные %s на этом разделе пропадут, строка /etc/fstab будет закомментирована" % point)
            layout.lost[point] = "удаляет раздел %s" % part["path"]
        else:
            warnings.append("Строка /etc/fstab для %s будет закомментирована" % point)
    if part["fstype"] == "swap":
        warnings.append("resume= загрузчика с этим разделом станет noresume: иначе загрузка ждала бы его без срока")
    disk["partitions"].remove(part)
    text = "Удалить раздел %s (%s, %s)" % (part["path"], part["fstype"] or "без ФС", size_text(part["size"]))
    step = {"do": "delete", "disk": disk["path"], "fstab": bool(part["fstab_mount"]), **_ref(part)}
    _release(part, step, warnings, back=False)
    return text, step, warnings


def op_resize(layout: Layout, op: dict[str, Any]):
    disk, part = layout.find(op.get("part"))
    reason, details = layout.resize_info(disk, part)
    if reason or not details:
        raise ModelError(reason or "Размер раздела не меняется")
    reason = layout.disk_reason(disk)
    if reason:
        raise ModelError(reason)
    start, size = _int(op.get("start"), "start"), _int(op.get("size"), "size")
    if start == part["start"] and size == part["size"]:
        raise ModelError("Размер и место раздела не изменились")
    low, high = details["min_start"], details["max_end"]
    if start < low or start + size > high:
        raise ModelError("Раздел выходит за свободное место рядом с ним (%s - %s)"
                         % (size_text(low), size_text(high)))
    if start != part["start"]:
        if not details["move"]:
            raise ModelError("Раздел нельзя переместить: " + (layout.busy_reason(part)
                                                               or "sfdisk хоста не умеет перемещать данные"))
        if start % ALIGN:
            raise ModelError("Начало раздела должно быть кратно 1 МиБ")
    if size != part["size"] and (start + size) % ALIGN and start + size != high:
        raise ModelError("Конец раздела должен быть кратен 1 МиБ")
    if size > part["size"] and not details["grow"]:
        raise ModelError("ФС %s нельзя увеличить%s" % (part["fstype"], " на смонтированном разделе"
                                                       if layout.mounted(part) else ""))
    if size < part["size"]:
        if not details["shrink"]:
            raise ModelError("ФС %s нельзя уменьшить%s" % (part["fstype"] or "без имени", ": сначала отключите раздел"
                                                           if layout.mounted(part) else ""))
        if size < details["min_size"]:
            raise ModelError("Меньше занятого места: не меньше %s" % size_text(details["min_size"]))
    step = {"do": "resize", "disk": disk["path"], "new_start": start, "new_size": size, **_ref(part)}
    moved = start != part["start"]
    info = FS.get(part["fstype"]) or {}
    offline = (moved or (size > part["size"] and not info.get("grow_online"))
               or (size < part["size"] and not info.get("shrink_online")))
    parts = []
    if size != part["size"]:
        parts.append("%s -> %s" % (size_text(part["size"]), size_text(size)))
    if moved:
        parts.append("начало %s -> %s" % (size_text(part["start"]), size_text(start)))
    text = "%s %s: %s" % ("Переместить" if moved and size == part["size"] else "Изменить размер", part["path"],
                          ", ".join(parts))
    warnings = []
    if moved:
        warnings.append("Перемещение переписывает все данные раздела: сбой питания во время него их испортит")
    _release(part, step, warnings, offline)
    part["start"], part["size"] = start, size
    Layout._sort(disk)
    return text, step, warnings


def op_format(layout: Layout, op: dict[str, Any]):
    disk, part = layout.find(op.get("part"))
    _need(layout.actions(disk, part), "format")
    fstype = op.get("fstype") or ""
    if fstype not in FORMATS:
        raise ModelError("Неподдерживаемая ФС: %s" % fstype)
    _need_fs_tool(layout, fstype)
    _fs_min(fstype, part["size"])
    label = _label(fstype, op.get("label"))
    warnings = []
    keep = ""
    if part["fstab_mount"].startswith("/") and part["fstype"] != "swap":
        warnings.append("Данные %s на этом разделе пропадут" % part["fstab_mount"])
        layout.lost[part["fstab_mount"]] = "форматирует раздел %s" % part["path"]
    if part["fstab_mount"] and part["uuid"] and fstype not in ("ntfs", "exfat", ""):
        keep = part["uuid"]
        if fstype != part["fstype"]:
            warnings.append("Строка /etc/fstab для %s получит тип %s" % (part["fstab_mount"], fstype))
    elif part["fstab_mount"]:
        warnings.append("Строка /etc/fstab для %s ссылается на прежнюю ФС" % part["fstab_mount"])
    step = {"do": "format", "disk": disk["path"], "new_fstype": fstype, "label": label, "keep_uuid": keep,
            "fstab": bool(part["fstab_mount"]), **_ref(part)}
    # Подключается обратно только ФС, которую подключит прежняя строка /etc/fstab (тот же UUID).
    _release(part, step, warnings, back=bool(keep))
    text = ("Форматировать %s в %s%s" % (part["path"], fstype, ", метка «%s»" % label if label else "")
            if fstype else "Очистить %s (без ФС)" % part["path"])
    part.update(fstype=fstype, label=label, uuid=keep, used=0 if fstype else None)
    return text, step, warnings


def op_label(layout: Layout, op: dict[str, Any]):
    disk, part = layout.find(op.get("part"))
    _need(layout.actions(disk, part), "label")
    label = _label(part["fstype"], op.get("label"))
    if part["fstype"] == "vfat":
        label = label.upper()
    step = {"do": "label", "disk": disk["path"], "label": label, **_ref(part)}
    text = "Метка ФС %s: «%s»" % (part["path"], label) if label else "Убрать метку ФС %s" % part["path"]
    warnings: list[str] = []
    _release(part, step, warnings, not (FS.get(part["fstype"]) or {}).get("label_mounted"))
    part["label"] = label
    return text, step, warnings


def op_uuid(layout: Layout, op: dict[str, Any]):
    disk, part = layout.find(op.get("part"))
    _need(layout.actions(disk, part), "uuid")
    warnings = ["Строки /etc/fstab с прежним UUID получат новый"] if part["fstab_mount"] else []
    step = {"do": "uuid", "disk": disk["path"], **_ref(part)}
    _release(part, step, warnings)
    part["uuid"] = ""
    return "Новый UUID ФС %s" % part["path"], step, warnings


def op_check(layout: Layout, op: dict[str, Any]):
    disk, part = layout.find(op.get("part"))
    _need(layout.actions(disk, part), "check")
    step = {"do": "check", "disk": disk["path"], **_ref(part)}
    text = "Проверить и исправить ФС %s (%s)" % (part["path"], part["fstype"])
    warnings: list[str] = []
    _release(part, step, warnings)
    return text, step, warnings


def op_name(layout: Layout, op: dict[str, Any]):
    disk, part = layout.find(op.get("part"))
    _need(layout.actions(disk, part), "name")
    name = _text(op.get("name"), "Имя раздела", NAME_MAX)
    if re.search(r"[\"\\]", name):
        raise ModelError("Имя раздела не может содержать кавычки и обратную косую черту")
    step = {"do": "name", "disk": disk["path"], "name": name, **_ref(part)}
    part["name"] = name
    return ("Имя раздела %s: «%s»" % (part["path"], name) if name else "Убрать имя раздела %s" % part["path"]), step, []


def op_type(layout: Layout, op: dict[str, Any]):
    disk, part = layout.find(op.get("part"))
    _need(layout.actions(disk, part), "type")
    code = resolve_type(disk["table"], op.get("type"))
    step = {"do": "type", "disk": disk["path"], "type": code, **_ref(part)}
    part["type"] = code
    return "Тип раздела %s: %s" % (part["path"], type_name(disk["table"], code)), step, []


def op_flags(layout: Layout, op: dict[str, Any]):
    disk, part = layout.find(op.get("part"))
    _need(layout.actions(disk, part), "flags")
    flags = op.get("flags")
    if not isinstance(flags, list) or any(not isinstance(f, str) for f in flags):
        raise ModelError("flags - список")
    known = GPT_ATTRS if disk["table"] == "gpt" else DOS_FLAGS
    unknown = [f for f in flags if f not in known]
    if unknown:
        raise ModelError("Неизвестные флаги: %s" % ", ".join(unknown))
    if disk["table"] == "gpt":
        values = [GPT_ATTRS[key][0] for key in GPT_ATTRS if key in flags] + gpt_attrs_other(part["attrs"])
        attrs = ",".join(values)
        step = {"do": "flags", "disk": disk["path"], "attrs": attrs, **_ref(part)}
        part["attrs"] = " ".join(values)
    else:
        part["bootable"] = "boot" in flags
        numbers = [p["number"] for p in disk["partitions"] if p["bootable"] and not p["new"]]
        if part["new"] and part["bootable"]:
            raise ModelError("Флаг boot ставится после создания раздела: примените очередь и поставьте его")
        step = {"do": "flags", "disk": disk["path"], "boot_numbers": numbers, **_ref(part)}
    text = "Флаги %s: %s" % (part["path"], ", ".join(flags) if flags else "нет")
    return text, step, []


def move_point(value: Any) -> str:
    """Папка системы для переноса: абсолютный путь без «..», не из MOVE_DENY."""
    raw = _text(value, "Папка", 256).strip() if isinstance(value, str) else ""
    point = raw.rstrip("/") or ("/" if raw else "")
    if point != "/" and (not MOVE_POINT_RE.match(point) or any(p in (".", "..") for p in point.split("/"))):
        raise ModelError("Папка - абсолютный путь из латинских букв, цифр и знаков ._+- (например /home)")
    for deny in MOVE_DENY:
        if point == deny or (deny not in ("/", "/var/run", "/var/lock", "/lost+found") and point.startswith(deny + "/")):
            raise ModelError("Папку %s нельзя перенести на отдельный раздел: без неё система не загрузится" % point
                             if deny not in ("/proc", "/sys", "/dev", "/run", "/tmp")
                             else "%s не лежит на диске" % point)
    return point


def op_move(layout: Layout, op: dict[str, Any]):
    disk, part = layout.find(op.get("part"))
    _need(layout.actions(disk, part), "move")
    point = move_point(op.get("point"))
    remove_old = op.get("remove_old") is True
    for lost, what in layout.lost.items():
        if point == lost or point.startswith(lost.rstrip("/") + "/"):
            raise ModelError("Данные %s лежали на отдельном разделе, а очередь раньше %s: перенос скопировал бы "
                             "пустую папку точки подключения. Поставьте перенос до этой операции" % (lost, what))
    warnings = []
    for other_disk in layout.disks:
        for other in other_disk["partitions"]:
            if other is not part and other["fstab_mount"] == point:
                warnings.append("%s сейчас отдельный раздел %s: его строка /etc/fstab будет закомментирована, "
                                "данные на нём останутся" % (point, other["path"]))
                other["fstab_mount"] = ""
    if not warnings:
        warnings.append("Прежняя папка будет удалена после проверки копии" if remove_old
                        else "Прежняя папка останется рядом как %s.dno-old" % point)
    step = {"do": "move", "disk": disk["path"], "point": point, "remove_old": remove_old, **_ref(part)}
    part["fstab_mount"] = point
    part["used"] = None
    return "Перенести %s на %s (%s)" % (point, part["path"], part["fstype"]), step, warnings


HANDLERS = {"table": op_table, "create": op_create, "delete": op_delete, "resize": op_resize,
            "format": op_format, "label": op_label, "uuid": op_uuid, "check": op_check, "name": op_name,
            "type": op_type, "flags": op_flags, "move": op_move}


def rough_text(op: Any) -> str:
    """Описание операции, которую не удалось проверить (без разметки)."""
    if not isinstance(op, dict):
        return "Неверная операция"
    target = op.get("part") or op.get("disk") or ""
    names = {"table": "Новая таблица", "create": "Создать раздел", "delete": "Удалить раздел",
             "resize": "Изменить размер", "format": "Форматировать", "label": "Метка ФС", "uuid": "Новый UUID",
             "check": "Проверить ФС", "name": "Имя раздела", "type": "Тип раздела", "flags": "Флаги",
             "move": "Перенести папку на"}
    return "%s %s" % (names.get(op.get("op"), "Операция %s" % op.get("op")), target)


def simulate(inspect: dict[str, Any], operations: Any, offline: bool = False, locked: Any = ()) -> dict[str, Any]:
    """Разметка после очереди и шаги для хоста; первая ошибка останавливает проверку остальных.

    offline - очередь для задания DNO Recovery (Layout(offline=True)): подключённые сейчас разделы
    там свободны, шаги без release."""
    if not isinstance(operations, list):
        raise ModelError("operations - список")
    if len(operations) > 200:
        raise ModelError("В очереди не больше 200 операций")
    layout = Layout(copy.deepcopy(inspect), offline=offline, locked=locked)
    items: list[dict[str, Any]] = []
    steps: list[dict[str, Any]] = []
    failed = False
    for index, op in enumerate(operations):
        if failed:
            items.append({"index": index, "text": rough_text(op), "error": "Не проверена: выше ошибка",
                          "warnings": [], "keys": []})
            continue
        try:
            if not isinstance(op, dict) or op.get("op") not in HANDLERS:
                raise ModelError("Неизвестная операция: %s" % (op.get("op") if isinstance(op, dict) else op))
            # Раздел системы, подключённый в системе, меняется в Recovery: заметка - до операции (удаление
            # убирает раздел из разметки).
            offline_notes = []
            if offline and isinstance(op.get("part"), str):
                try:
                    target = layout.find(op["part"])[1]
                except ModelError:
                    target = None
                if target is not None and target.get("was_mounted"):
                    offline_notes.append("%s (%s) изменяется в DNO Recovery: система в это время не загружена" % (
                        target["path"], ", ".join(target["was_mounted"])))
            text, step, warnings = HANDLERS[op["op"]](layout, op)
            warnings = list(warnings) + [note for note in offline_notes if note not in warnings]
        except ModelError as error:
            failed = True
            items.append({"index": index, "text": rough_text(op), "error": str(error), "warnings": [], "keys": []})
            continue
        keys = [k for k in (op.get("part"), "new:%s" % op.get("id") if op.get("op") == "create" else None) if k]
        for key in keys:
            try:
                part = layout.find(key)[1]
            except ModelError:
                continue
            part["pending"].append(text)
        step.update(index=index, text=text)
        steps.append(step)
        items.append({"index": index, "text": text, "error": "", "warnings": warnings, "keys": keys})
    return {"ok": not failed, "operations": items, "steps": steps, "disks": layout.export(),
            "mode": "recovery" if offline else "system",
            "formats": [f for f in FORMATS if not f or has_tool(layout.tools, FS[f]["mkfs"])],
            "types": {"gpt": [{"key": k, "code": v[0], "text": v[1]} for k, v in GPT_TYPES.items()],
                      "dos": [{"key": k, "code": v[0], "text": v[1]} for k, v in DOS_TYPES.items()]},
            "flags": {"gpt": [{"key": k, "text": v[1]} for k, v in GPT_ATTRS.items()],
                      "dos": [{"key": k, "text": v} for k, v in DOS_FLAGS.items()]},
            "label_max": {fs: info["label_max"] for fs, info in FS.items()},
            "fs_min": {fs: info["min"] for fs, info in FS.items()}}


# ---------------------------------------------------------------------- задание DNO Recovery
#
# В Recovery имена устройств могут отличаться от имён в системе (порядок дисков /dev/sdX), поэтому
# задание описывает диски признаками (идентификатор таблицы разделов, серийный номер, размер), а
# Recovery переводит пути очереди на свои по этим признакам.


def disk_identity(disk: dict[str, Any]) -> str:
    """Признак диска, не зависящий от имени устройства."""
    if disk.get("table_id"):
        return "table:%s" % str(disk["table_id"]).lower()
    if disk.get("serial"):
        return "serial:%s:%s" % (disk["serial"], int(disk.get("size") or 0))
    return "size:%s:%s" % (int(disk.get("size") or 0), disk.get("model") or "")


def touched_disks(inspect: dict[str, Any], operations: list[Any]) -> set[str]:
    """Пути дисков, которые меняет очередь (разделы ищутся по ключу и пути, new:<id> - по операции create)."""
    owner = {}
    for disk in inspect.get("disks") or []:
        for part in disk.get("partitions") or []:
            for key in (part.get("key"), part.get("path")):
                if key:
                    owner[key] = disk.get("path") or ""
    created = {}
    paths: set[str] = set()
    for op in operations:
        if not isinstance(op, dict):
            continue
        if isinstance(op.get("disk"), str) and op["disk"]:
            paths.add(op["disk"])
            if op.get("op") == "create" and op.get("id"):
                created["new:%s" % op["id"]] = op["disk"]
        part = op.get("part")
        if isinstance(part, str) and part:
            disk = owner.get(part) or created.get(part)
            if disk:
                paths.add(disk)
    return paths


def job_disks(inspect: dict[str, Any], paths: set[str] | None = None) -> list[dict[str, Any]]:
    """Диски анализа для задания (paths - только эти): путь, признак и номера разделов с путями."""
    return [{"path": disk.get("path") or "", "identity": disk_identity(disk),
             "partitions": [{"path": part.get("path") or "", "number": int(part.get("number") or 0)}
                            for part in disk.get("partitions") or []]}
            for disk in inspect.get("disks") or [] if paths is None or disk.get("path") in paths]


def path_map(expected: list[dict[str, Any]], inspect: dict[str, Any]) -> dict[str, str]:
    """Прежние пути дисков и разделов задания -> пути этой загрузки (по признакам дисков и номерам)."""
    found: dict[str, list[dict[str, Any]]] = {}
    for disk in inspect.get("disks") or []:
        found.setdefault(disk_identity(disk), []).append(disk)
    mapping: dict[str, str] = {}
    for item in expected:
        matches = found.get(str(item.get("identity") or ""), [])
        if len(matches) != 1:
            raise ModelError("Диск %s задания %s" % (item.get("path"), "не найден" if not matches
                                                      else "найден несколько раз (одинаковые признаки)"))
        disk = matches[0]
        mapping[str(item.get("path"))] = disk.get("path") or ""
        numbers = {int(part.get("number") or 0): part.get("path") or "" for part in disk.get("partitions") or []}
        for part in item.get("partitions") or []:
            number = int(part.get("number") or 0)
            if number not in numbers:
                raise ModelError("Раздела %d на диске %s нет" % (number, disk.get("path")))
            mapping[str(part.get("path"))] = numbers[number]
    return mapping


def translate(operations: list[Any], mapping: dict[str, str]) -> list[Any]:
    """Очередь с путями дисков и разделов этой загрузки (new:<id> не меняется)."""
    result = []
    for op in operations:
        if not isinstance(op, dict):
            result.append(op)
            continue
        op = dict(op)
        for key in ("disk", "part"):
            value = op.get(key)
            if isinstance(value, str) and value in mapping:
                op[key] = mapping[value]
        result.append(op)
    return result


def offline_fingerprint(inspect: dict[str, Any], paths: set[str] | None = None) -> str:
    """Отпечаток разметки без подключений, подкачки и имён устройств: одинаков в системе и в Recovery.
    paths - только эти диски (те, что меняет задание: другие диски, например флешка, могли смениться)."""
    disks = []
    for disk in inspect.get("disks") or []:
        if paths is not None and disk.get("path") not in paths:
            continue
        parts = sorted([part.get(key) for key in (
            "number", "start", "size", "fstype", "label", "uuid", "partuuid", "partlabel", "type", "attrs",
            "bootable", "extended")] for part in disk.get("partitions") or [])
        disks.append([disk_identity(disk)] + [disk.get(key) for key in ("size", "table", "table_id", "ro", "fstype")]
                     + [parts])
    disks.sort(key=lambda item: str(item[0]))
    text = json.dumps(disks, ensure_ascii=False, sort_keys=True, default=str)
    return hashlib.sha256(text.encode("utf-8")).hexdigest()[:32]
