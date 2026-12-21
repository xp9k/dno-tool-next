"""Раскладка разделов источника на цели (чистые функции, без SSH).

Вход - ответы "inspect" скрипта хоста. Для каждой цели и каждого выбранного раздела
источника считается действие: заменить раздел цели с той же меткой или точкой монтирования,
занять свободную область, взять место у другого раздела цели (сжатие), скопировать файлы в
существующую ФС раздела цели без очистки (merge, только по выбору оператора) или ничего. Сжатие:
btrfs - на лету, ext2/3/4 - сразу (смонтированный отключается на время сжатия, программы на нём
завершаются), ext с точкой, без которой система не работает, - при перезагрузке.
Оператор может закрепить выбор ячейки (pins); закреплённые строки раскладываются первыми.
"""

from __future__ import annotations

import copy
import hashlib
import json
from dataclasses import dataclass, field
from typing import Any

MIB = 1024 * 1024
GIB = 1024 * MIB
SUPPORTED = ("ext2", "ext3", "ext4", "xfs", "btrfs", "vfat")
MKFS_TOOL = {"ext2": "mkfs_ext2", "ext3": "mkfs_ext3", "ext4": "mkfs_ext4", "xfs": "mkfs_xfs",
             "btrfs": "mkfs_btrfs", "vfat": "mkfs_vfat", "swap": "mkswap"}
# Точки монтирования, которые копия не занимает по умолчанию: они есть у самой цели.
SYSTEM_MOUNTS = ("/", "/boot", "/boot/efi", "/efi")
# Точки, без которых работающая система не обходится: на лету не отключаются (как в скрипте хоста).
# /boot и раздел EFI работающей системе не нужны: их можно отключить и заменить на лету.
LIVE_BLOCKED = ("/", "/usr", "/var", "/tmp")
# Не заменяются и с перезагрузкой: корень и /usr (его монтирует initramfs).
REBOOT_BLOCKED = ("/", "/usr")
EXT = ("ext2", "ext3", "ext4")
# Действия, при которых раздел переносится.
ACTIVE = ("replace", "free", "shrink", "merge")
ESP_GUID = "c12a7328-f81f-11d2-ba4b-00a0c93ec93b"
BIOS_GRUB_GUID = "21686148-6449-6e6f-744e-656564454649"
# Типы разделов для копии образом, если таблицы источника и цели разные.
DATA_FS = ("ntfs", "exfat", "vfat", "msdos")
REBOOT_OFF = "Нужна перезагрузка цели: включите «Разрешить перезагрузку целей»"


def mib_up(value: int) -> int:
    return (int(value) + MIB - 1) // MIB * MIB


def mib_down(value: int) -> int:
    return int(value) // MIB * MIB


def size_text(value: int | float | None) -> str:
    size = float(value or 0)
    for unit in ("Б", "КиБ", "МиБ", "ГиБ", "ТиБ"):
        if size < 1024 or unit == "ТиБ":
            return f"{size:.0f} {unit}" if unit == "Б" else f"{size:.1f} {unit}"
        size /= 1024
    return ""


def min_size(part: dict[str, Any]) -> int:
    """Наименьший раздел цели, в который поместятся данные раздела источника."""
    if part.get("kind") == "swap" or part.get("image") or part.get("method") == "image":
        return mib_up(part.get("size") or 0)
    used = int(part.get("used") or 0)
    fstype = part.get("fstype")
    if fstype in ("ext2", "ext3", "ext4"):
        value = used * 1.10 + 256 * MIB
    elif fstype == "xfs":
        value = max(300 * MIB, used * 1.10 + 128 * MIB)
    elif fstype == "btrfs":
        value = used * 1.20 + 512 * MIB
    elif fstype == "vfat":
        value = max(33 * MIB, used * 1.05 + 8 * MIB)
    else:
        value = used + 256 * MIB
    return mib_up(int(value))


def source_mount(part: dict[str, Any]) -> str:
    mounts = part.get("mountpoints") or []
    return part.get("fstab_mount") or (mounts[0] if mounts else "")


def source_rows(inspect: dict[str, Any], selection: list[dict[str, Any]]) -> list[dict[str, Any]]:
    """Выбранные разделы источника в порядке диска; недоступные и чужие ключи отбрасываются с ошибкой."""
    parts = {p["key"]: p for disk in inspect.get("disks") or [] for p in disk.get("partitions") or []}
    wanted = {}
    for item in selection:
        key = item.get("key")
        if key not in parts:
            raise ValueError(f"Нет раздела {key} на источнике")
        part = parts[key]
        if part.get("swap"):
            if not item.get("swap", True):
                continue
            kind = "swap"
        elif part.get("available"):
            kind = "fs"
        else:
            raise ValueError(f"Раздел {key} недоступен: {part.get('reason') or ''}".strip())
        wanted[key] = kind
    rows = []
    for disk in inspect.get("disks") or []:
        for part in disk.get("partitions") or []:
            if part["key"] not in wanted:
                continue
            image = wanted[part["key"]] == "fs" and part.get("method") == "image"
            size = int(part.get("size") or 0)
            rows.append({
                "key": part["key"], "kind": wanted[part["key"]], "fstype": "swap" if wanted[part["key"]] == "swap" else part.get("fstype"),
                "size": size, "used": size if image else int(part.get("used") or 0), "label": part.get("label") or "",
                "image": image, "parttype": part.get("type") or part.get("parttype") or "", "table": disk.get("table") or "",
                "partlabel": part.get("partlabel") or "", "mount": source_mount(part), "role": part.get("role") or "data",
                "uuid": part.get("uuid") or "", "partuuid": part.get("partuuid") or "", "path": part.get("path") or "",
                "method": part.get("method") or "", "majmin": part.get("majmin") or "",
                "mountpoints": list(part.get("mountpoints") or []), "system": bool(part.get("system")),
                "btrfs": part.get("btrfs") or {}, "stream": part.get("stream") or {},
                "start": int(part.get("start") or 0), "number": int(part.get("number") or 0),
                "disk_id": (disk.get("table_id") or "").lower(), "from_image": bool(inspect.get("image")),
            })
    return rows


@dataclass
class _Region:
    disk: str
    origin: int          # начало области при анализе: по нему ссылается выбор оператора
    start: int
    size: int
    new_table: bool = False


@dataclass
class _State:
    regions: list[_Region]
    used_parts: set[str] = field(default_factory=set)
    primary: dict[str, int] = field(default_factory=dict)
    shrink: dict[str, int] = field(default_factory=dict)     # раздел -> сколько отдаёт


def _target_parts(target: dict[str, Any]) -> list[tuple[dict, dict]]:
    return [(disk, part) for disk in target.get("disks") or [] for part in disk.get("partitions") or []]


def _replaceable(disk: dict, part: dict) -> str:
    """Причина, по которой раздел цели нельзя заменить без перезагрузки, или пустая строка."""
    if disk.get("removable") or disk.get("ro"):
        return disk.get("reason") or "Диск недоступен"
    if part.get("extended"):
        return "Расширенный раздел"
    if part.get("holders"):
        return "Раздел используется (device-mapper)"
    if part.get("parttype") == "21686148-6449-6e6f-744e-656564454649":
        return "Раздел загрузчика BIOS"
    if part.get("mountpoints"):
        return "mounted"
    if part.get("swap_active"):
        return "Раздел используется как swap"
    return ""


def mount_blocked(target: str, blocked: tuple[str, ...]) -> bool:
    """Точка из списка или внутри неё (корень - только сам корень)."""
    return any(target == item or (item != "/" and target.startswith(item + "/")) for item in blocked)


def _part_text(part: dict) -> str:
    bits = [part.get("fstype") or "без ФС"]
    if part.get("label"):
        bits.append(f"«{part['label']}»")
    if part.get("fstab_mount"):
        bits.append(part["fstab_mount"])
    return f"{part['path']} ({', '.join(bits)}, {size_text(part.get('size'))})"


def _matches(source: dict, part: dict) -> bool:
    if source["label"] and source["label"] == part.get("label"):
        return True
    if source["partlabel"] and source["partlabel"] == part.get("partlabel"):
        return True
    return bool(source["mount"]) and source["mount"] == part.get("fstab_mount")


def _dos_full(disk: dict, state: _State) -> bool:
    if disk.get("table") != "dos":
        return False
    return bool(disk.get("extended")) or state.primary.get(disk["path"], disk.get("primary", 0)) >= 4


def _shrink_room(part: dict) -> int:
    """Сколько раздел может отдать при сжатии (с запасом под данные и рост)."""
    size = int(part.get("size") or 0)
    used = int(part.get("used") or 0)
    allocated = int(part.get("allocated") or used)
    keep = max(allocated + 2 * GIB, used + max(5 * GIB, size // 10))
    return max(0, mib_down(size - keep))


def _users_text(part: dict) -> str:
    """Кто работает на разделе цели (по анализу): программы и пользователи."""
    bits = []
    users = [str(u) for u in part.get("users") or []]
    if users:
        bits.append("программы " + ", ".join(users[:6]) + (" и другие" if len(users) > 6 else ""))
    sessions = [str(u) for u in part.get("sessions") or []]
    if sessions:
        bits.append("сеансы " + ", ".join(sessions))
    return "; ".join(bits)


def _shrink_mode(disk: dict, part: dict) -> tuple[str, str | None]:
    """Способ сжатия раздела цели и причина отказа.

    online - btrfs (смонтированный - на лету, иначе через временное монтирование); now - ext2/3/4
    сразу (смонтированный отключается на время сжатия); reboot - ext с точкой, без которой система
    не работает, при загрузке. Пустой способ - нельзя: причина для пункта выбора или None, если
    раздел в списке не показывается.
    """
    if disk.get("removable") or disk.get("ro") or not disk.get("usable", True):
        return "", None
    if part.get("extended") or part.get("logical") or part.get("holders") or part.get("swap_active"):
        return "", None
    fstype = part.get("fstype")
    mounts = part.get("mountpoints") or []
    if fstype == "btrfs":
        if part.get("btrfs_devices", 1) > 1:
            return "", "btrfs на нескольких устройствах"
        if part.get("mounted_ro"):
            return "", "btrfs смонтирован только для чтения"
        if part.get("system") and part.get("shrink_reason") and not part.get("can_shrink_online", True):
            return "", part["shrink_reason"]
        return "online", ""
    if fstype in EXT:
        if part.get("system") or any(mount_blocked(m, LIVE_BLOCKED) for m in mounts):
            return "reboot", ""
        return "now", ""
    if fstype == "xfs":
        return "", "XFS нельзя уменьшить"
    return "", None


def _shrink_label(part: dict) -> str:
    mounts = part.get("mountpoints") or []
    bits = [part.get("fstype") or "?"] + mounts[:2]
    return f"{'системного ' if part.get('system') else ''}{part['path']} ({', '.join(bits)})"


def plan_target(sources: list[dict[str, Any]], target: dict[str, Any],
                pins: dict[str, str] | None = None, allow_reboot: bool = False) -> list[dict[str, Any]]:
    """Строки плана одной цели в порядке разделов источника.

    allow_reboot - можно предлагать действия с перезагрузкой цели (сжатие ext с системной точкой,
    замена занятых системных точек вроде /var); без него они видны выключенными с причиной.
    """
    pins = pins or {}
    tools = target.get("tools") or {}
    fstab_mounts = set(target.get("fstab_mounts") or [])
    # Строки fstab цели без устройства (UUID пересоздан прежним неудачным переносом): точка источника,
    # которой такая строка принадлежит, достаётся разделу, который её заменяет или создаёт.
    stale = {e["file"]: e for e in target.get("fstab_stale") or [] if isinstance(e, dict) and e.get("file")}
    disks = {disk["path"]: disk for disk in target.get("disks") or []}
    state = _State(regions=[_Region(disk["path"], int(r["start"]), int(r["start"]), int(r["size"]),
                                    bool(disk.get("new_table")))
                            for disk in target.get("disks") or [] if disk.get("usable")
                            for r in disk.get("free") or []])
    parts = _target_parts(target)
    rows: dict[str, dict[str, Any]] = {}
    order = sorted(sources, key=lambda s: (s["key"] not in pins, -min_size(s)))
    for source in order:
        rows[source["key"]] = _plan_row(source, target, pins.get(source["key"]), state, parts, disks,
                                        tools, fstab_mounts, allow_reboot, stale)
    _place_shrunk(rows, parts, state)
    result = []
    for source in sources:
        row = rows[source["key"]]
        mount_pin = pins.get("mount:" + source["key"])
        if row["action"] in ("free", "shrink") and mount_pin is not None and not row["image"]:
            row["mount"] = mount_pin if isinstance(mount_pin, str) else ""
        result.append(row)
    return result


def _stale_text(line: dict, device: str) -> str:
    return (f"Строка /etc/fstab цели для {line['file']} ведёт на раздел, которого нет ({line['spec']}): "
            f"после переноса она будет указывать на {device}")


def _new_row(source: dict[str, Any]) -> dict[str, Any]:
    """Строка плана без действия.

    fs_uuid - UUID новой ФС раздела из файла образа (UUID раздела образа: на него ссылаются fstab и
    загрузчик восстановленной системы), partuuid - PARTUUID нового раздела GPT оттуда же.
    """
    need = min_size(source)
    desired = max(need, mib_up(source["size"]))
    image = bool(source.get("image"))
    return {
        "key": source["key"], "kind": source["kind"], "fstype": source["fstype"], "label": source["label"],
        "name": source["partlabel"], "min_size": need, "desired": desired, "action": "none", "choice": "",
        "device": "", "disk": "", "start": 0, "size": 0, "number": 0, "mount": "", "target_mount": "",
        "old_uuid": "", "new_table": False, "warnings": [], "reason": "", "choices": [],
        "swap": source["kind"] == "swap", "role": source.get("role") or "data",
        "unmount": [], "hide": [], "reboot": False, "offline": False, "image": image, "part_type": "",
        "keep_uuid": False, "shrink": "", "shrink_fstype": "", "shrink_unmount": [], "target_fstype": "",
        "fstab_mount": "", "fs_uuid": "", "partuuid": "",
    }


def _plan_row(source, target, pin, state: _State, parts, disks, tools, fstab_mounts,
              allow_reboot=False, stale=None) -> dict[str, Any]:
    row = _plan_choice(source, target, pin, state, parts, disks, tools, fstab_mounts, allow_reboot, stale)
    _image_identity(row, source, target, disks)
    return row


def _target_ids(target: dict[str, Any], skip_disk: str = "") -> tuple[set[str], set[str]]:
    """UUID ФС и PARTUUID разделов цели (кроме диска skip_disk) в нижнем регистре."""
    uuids, partuuids = set(), set()
    for disk, part in _target_parts(target):
        if skip_disk and disk.get("path") == skip_disk:
            continue
        if part.get("uuid"):
            uuids.add(str(part["uuid"]).lower())
        if part.get("partuuid"):
            partuuids.add(str(part["partuuid"]).lower())
    return uuids, partuuids


def _image_identity(row: dict[str, Any], source: dict[str, Any], target: dict[str, Any], disks) -> None:
    """Раздел из файла образа получает UUID ФС (и PARTUUID нового раздела GPT) раздела образа.

    На них ссылаются /etc/fstab, настройки загрузчика и параметры ядра восстановленной системы: с новым
    UUID она не загружалась (не находила разделы). UUID не берётся, если на цели уже есть раздел с таким
    (две ФС с одним UUID на одной машине путают загрузку). Заменяемый раздел меняет свой UUID на UUID
    образа, только если образ снят с этого же диска (тот же идентификатор таблицы): иначе раздел
    сохраняет прежний UUID цели, на который ссылается её fstab.
    """
    if not source.get("from_image") or row["action"] not in ("replace", "free", "shrink"):
        return
    uuid = str(source.get("uuid") or "").lower()
    partuuid = str(source.get("partuuid") or "").lower()
    uuids, partuuids = _target_ids(target)
    disk = disks.get(row["disk"]) or {}
    if row["action"] == "replace":
        old = str(row.get("old_uuid") or "").lower()
        same_disk = bool(source.get("disk_id")) and source["disk_id"] == str(disk.get("table_id") or "").lower()
        if uuid and uuid != old and same_disk and uuid not in uuids - {old}:
            row["fs_uuid"] = source["uuid"]
        return
    if uuid and uuid not in uuids:
        row["fs_uuid"] = source["uuid"]
    elif uuid:
        row["warnings"].append(f"UUID {source['uuid']} раздела образа уже есть на цели: новый раздел получит новый "
                               "UUID, ссылки на прежний в fstab и загрузчике нужно будет поправить")
    table = disk.get("table") or ("gpt" if row.get("new_table") else "")
    if partuuid and table == "gpt" and partuuid not in partuuids:
        row["partuuid"] = source["partuuid"]


def _plan_choice(source, target, pin, state: _State, parts, disks, tools, fstab_mounts,
                 allow_reboot=False, stale=None) -> dict[str, Any]:
    need = min_size(source)
    desired = max(need, mib_up(source["size"]))
    image = bool(source.get("image"))
    row = _new_row(source)
    blocked = _stream_reason(source, tools)
    if blocked:
        row["reason"] = blocked
        row["choices"] = [{"value": "skip", "text": "Не переносить", "enabled": True, "reason": ""}]
        row["action"] = "none"
        return row
    tool = MKFS_TOOL.get(source["fstype"] or "")
    # Без mkfs этой ФС новый раздел не создать, но файлы в существующую ФС скопировать можно.
    no_mkfs = f"На цели нет {tool.replace('_', '.')}" if not image and tools and tool and not tools.get(tool) else ""
    replace_parts = [] if no_mkfs else parts
    regions = [] if no_mkfs else state.regions
    stale_line = (stale or {}).get(source["mount"]) if source["mount"] and source["kind"] != "swap" else None
    default_mount = source["mount"] if source["mount"] and source["mount"] not in SYSTEM_MOUNTS \
        and (source["mount"] not in fstab_mounts or stale_line) else ""
    if source["kind"] == "swap" or image:
        default_mount = ""
    # Раздел цели без точки, который, видимо, и был этой точкой: единственный подходящий по ФС и размеру.
    stale_part = ""
    if stale_line:
        orphans = [part for disk, part in replace_parts
                   if not _replaceable(disk, part) and not part.get("fstab_mount") and part["path"] not in state.used_parts
                   and (part.get("fstype") or "") in ("", stale_line.get("vfstype") or "")
                   and int(part.get("size") or 0) >= need]
        stale_part = orphans[0]["path"] if len(orphans) == 1 else ""
    choices: list[dict[str, Any]] = []
    auto = None
    # 1. Замена раздела цели.
    for disk, part in replace_parts:
        reason = _replaceable(disk, part)
        if part["path"] in state.used_parts or part["path"] in state.shrink:
            continue
        if reason == "mounted":
            if source["kind"] == "swap" or part.get("fstype") == "swap":
                continue
            mounts = list(part.get("mountpoints") or [])
            matched = _matches(source, part)
            if part.get("system") or any(mount_blocked(m, REBOOT_BLOCKED) for m in mounts):
                if matched:
                    choices.append({"value": f"replace_reboot:{part['path']}", "enabled": False,
                                    "text": f"Заменить смонтированный {_part_text(part)}",
                                    "reason": f"Раздел нужен для загрузки системы цели ({', '.join(mounts)})"})
                continue
            if int(part.get("size") or 0) < need:
                continue
            live = not any(mount_blocked(m, LIVE_BLOCKED) for m in mounts)
            if live:
                value = f"replace_live:{part['path']}"
                choices.append({"value": value, "enabled": True, "reason": "", "text": f"Заменить {_part_text(part)}"})
                if auto is None and matched:
                    auto = value
            if live:
                # Точка отключается на лету: перезагрузка нужна только системным точкам вроде /var.
                continue
            entry = {"value": f"replace_reboot:{part['path']}", "enabled": allow_reboot,
                     "reason": "" if allow_reboot else REBOOT_OFF,
                     "text": f"Заменить {_part_text(part)} с перезагрузкой (не подключится при загрузке)"}
            if not part.get("fstab_mount"):
                entry.update(enabled=False, reason="Точка монтирования не из fstab цели: отключить её при загрузке нельзя")
            choices.append(entry)
            if auto is None and matched and entry["enabled"]:
                auto = entry["value"]
            continue
        if reason or part.get("fstype") == "swap" and source["kind"] != "swap":
            continue
        if int(part.get("size") or 0) < need:
            continue
        value = f"replace:{part['path']}"
        choices.append({"value": value, "enabled": True, "reason": "",
                        "text": f"Заменить {_part_text(part)}"})
        if auto is None and (_matches(source, part) or part["path"] == stale_part):
            auto = value
    # 2. Свободные области.
    for region in regions:
        disk = disks.get(region.disk) or {}
        if _dos_full(disk, state):
            continue
        if region.size < need:
            continue
        text = f"Свободное место на {region.disk} с {size_text(region.start)}, {size_text(region.size)}"
        if region.new_table:
            text += " (новая таблица GPT)"
        choices.append({"value": f"free:{region.disk}:{region.origin}", "enabled": True, "reason": "", "text": text})
    if auto is None:
        best = [r for r in regions if r.size >= desired and not _dos_full(disks.get(r.disk) or {}, state)]
        fits = [r for r in regions if r.size >= need and not _dos_full(disks.get(r.disk) or {}, state)]
        if best:
            region = min(best, key=lambda r: r.size)
            auto = f"free:{region.disk}:{region.origin}"
        elif fits:
            region = max(fits, key=lambda r: r.size)
            auto = f"free:{region.disk}:{region.origin}"
    # 3. Место у раздела цели (сжатие): сначала системный, затем по порядку дисков.
    quiet: list[str] = []
    rebooting: list[str] = []
    offline = target.get("offline") or {}
    for disk, part in sorted(replace_parts, key=lambda item: not item[1].get("system")):
        if part["path"] in state.used_parts:
            continue
        mode, why = _shrink_mode(disk, part)
        if not mode and why is None:
            continue
        path = part["path"]
        label = _shrink_label(part)
        room = max(0, _shrink_room(part) - state.shrink.get(path, 0))
        mounts = list(part.get("mountpoints") or [])
        value = ("shrink_reboot:" if mode == "reboot" else "shrink:") + path
        entry = {"value": value, "enabled": False, "reason": "", "text": f"Взять место у {label}"}
        if not mode:
            entry["reason"] = why
            choices.append(entry)
            continue
        if mode == "reboot":
            entry["text"] = f"Взять у {label} с перезагрузкой, можно до {size_text(room)}"
        elif mode == "now" and mounts:
            entry["text"] = f"Взять у {label}, можно до {size_text(room)}"
        else:
            entry["text"] = f"Взять у {label}, можно до {size_text(room)}"
        if _dos_full(disk, state):
            entry["reason"] = "На диске MBR нет места для ещё одного основного раздела"
        elif mode == "reboot" and not offline.get("ok"):
            entry["reason"] = offline.get("reason") or "Цель не умеет сжимать раздел при загрузке"
        elif room < need:
            entry["reason"] = f"У {path} можно взять только {size_text(room)}"
        elif mode == "reboot" and not allow_reboot:
            entry["reason"] = REBOOT_OFF
        else:
            entry["enabled"] = True
            if mode == "reboot":
                rebooting.append(value)
            elif mode == "online" or not mounts:
                quiet.append(value)
        choices.append(entry)
    if auto is None:
        # Сам по себе план не отключает занятые точки: это выбирает оператор в ячейке.
        auto = (quiet or rebooting or [None])[0]
    # 4. Копирование файлов в существующую ФС (план сам его не выбирает).
    choices += _merge_choices(source, parts, state)
    choices.append({"value": "skip", "text": "Не переносить", "enabled": True, "reason": ""})
    row["choices"] = choices
    enabled = {c["value"] for c in choices if c["enabled"]}
    choice = pin if pin in enabled else auto
    if pin and pin not in enabled:
        row["warnings"].append("Прежний выбор больше недоступен: план пересчитан")
    if choice is None and no_mkfs:
        row["reason"] = no_mkfs
        return row
    if choice is None:
        row["reason"] = f"Нет места для раздела (нужно не меньше {size_text(need)})"
        disabled = [c for c in choices if not c["enabled"]]
        if disabled:
            row["reason"] += ". " + disabled[0]["reason"]
        return row
    row["choice"] = choice
    action, _, ref = choice.partition(":")
    if action == "skip":
        row["action"] = "skip"
        return row
    if action in ("replace", "replace_live", "replace_reboot"):
        disk, part = next((d, p) for d, p in parts if p["path"] == ref)
        state.used_parts.add(ref)
        mounts = list(part.get("mountpoints") or [])
        row.update(action="replace", device=ref, disk=disk["path"], start=int(part.get("start") or 0),
                   size=int(part.get("size") or 0), number=int(part.get("number") or 0),
                   old_uuid=part.get("uuid") or "",
                   target_mount=part.get("fstab_mount") or (mounts[0] if mounts else ""),
                   fstab_mount=part.get("fstab_mount") or "")
        if stale_line and not part.get("fstab_mount") and not mounts:
            row.update(target_mount=stale_line["file"], fstab_mount=stale_line["file"])
            row["warnings"].append(_stale_text(stale_line, ref))
        if part.get("fstype"):
            row["warnings"].append(f"Данные {part['path']} ({part.get('fstype')}) будут уничтожены")
        points = set(mounts) | ({part["fstab_mount"]} if part.get("fstab_mount") else set())
        efi = part.get("role") == "efi" or str(part.get("parttype") or "").lower() == ESP_GUID
        # Новая ФС получает прежний UUID раздела (если формат подходит): на него ссылается fstab цели,
        # и он остаётся верным даже после неудачного переноса.
        row["keep_uuid"] = bool(part.get("uuid"))
        if efi and source["fstype"] == "vfat" and not image:
            row["warnings"].append("Загрузчик цели в разделе EFI заменится содержимым источника "
                                   "(номер тома и записи загрузки прошивки сохранятся)")
        elif "/boot" in points:
            row["warnings"].append("Ядра и загрузчик цели в /boot заменятся содержимым источника")
        if action == "replace_live":
            row["unmount"] = mounts
            row["warnings"].append(f"{part['path']} отключится от {', '.join(mounts)} на время переноса")
            users = _users_text(part)
            if users:
                row["warnings"].append(f"На {', '.join(mounts)} сейчас работают {users}: они будут завершены")
        elif action == "replace_reboot":
            row.update(reboot=True, hide=mounts)
            row["warnings"].append(f"Цель перезагрузится до переноса ({', '.join(mounts)} не подключится) и после него")
        if image and int(part.get("size") or 0) > desired:
            row["warnings"].append(f"Образ меньше раздела {part['path']}: остаток раздела не используется")
        return row
    if action == "merge":
        disk, part = next((d, p) for d, p in parts if p["path"] == ref)
        state.used_parts.add(ref)
        mounts = list(part.get("mountpoints") or [])
        row.update(action="merge", device=ref, disk=disk["path"], size=int(part.get("size") or 0),
                   number=int(part.get("number") or 0), target_fstype=part.get("fstype") or "",
                   target_mount=part.get("fstab_mount") or (mounts[0] if mounts else ""))
        row["warnings"].append(f"Файлы источника допишутся в {ref}: совпадающие по имени заменятся, "
                               "остальные данные раздела сохранятся")
        avail = part.get("avail")
        if isinstance(avail, int) and avail < int(source.get("used") or 0):
            row["warnings"].append(f"На {ref} свободно {size_text(avail)}, данные источника занимают "
                                   f"{size_text(source.get('used'))}: места может не хватить")
        if mounts:
            row["warnings"].append(f"{ref} смонтирован ({', '.join(mounts)}): файлы пишутся в работающую систему")
        return row
    if action == "free":
        disk_path, _, origin = ref.rpartition(":")
        region = next(r for r in state.regions if r.disk == disk_path and r.origin == int(origin))
        size = desired if region.size >= desired else mib_down(region.size)
        if size < desired:
            row["warnings"].append(f"Раздел меньше исходного ({size_text(size)} из {size_text(source['size'])}): "
                                   "данные помещаются")
        row.update(action="free", disk=disk_path, start=region.start, size=size, new_table=region.new_table,
                   mount=default_mount)
        if stale_line and default_mount:
            row["warnings"].append(_stale_text(stale_line, "новый раздел"))
        region.start += size
        region.size -= size
        if region.new_table:
            for other in state.regions:
                if other.disk == disk_path:
                    other.new_table = False
            row["new_table"] = True
        disk = disks.get(disk_path) or {}
        row["part_type"] = _image_type(source, disk) if image else ""
        if disk.get("table") == "dos":
            state.primary[disk_path] = state.primary.get(disk_path, disk.get("primary", 0)) + 1
        return row
    if action in ("shrink", "shrink_reboot"):
        sdisk, spart = next((d, p) for d, p in parts if p["path"] == ref)
        mode = _shrink_mode(sdisk, spart)[0]
        room = _shrink_room(spart) - state.shrink.get(ref, 0)
        size = desired if room >= desired else mib_down(room)
        if size < desired:
            row["warnings"].append(f"Раздел меньше исходного ({size_text(size)} из {size_text(source['size'])}): "
                                   "данные помещаются")
        state.shrink[ref] = state.shrink.get(ref, 0) + size
        row.update(action="shrink", disk=sdisk["path"], size=size, mount=default_mount, shrink=ref,
                   shrink_fstype=spart.get("fstype") or "")
        if stale_line and default_mount:
            row["warnings"].append(_stale_text(stale_line, "новый раздел"))
        row["part_type"] = _image_type(source, sdisk) if image else ""
        title = "Системный раздел" if spart.get("system") else "Раздел"
        row["warnings"].append(f"{title} {ref} уменьшится на {size_text(size)}")
        mounts = list(spart.get("mountpoints") or [])
        if mode == "now" and mounts:
            row["shrink_unmount"] = mounts
            row["warnings"].append(f"{ref} отключится от {', '.join(mounts)} на время сжатия")
            users = _users_text(spart)
            if users:
                row["warnings"].append(f"На {', '.join(mounts)} сейчас работают {users}: они будут завершены")
        if action == "shrink_reboot":
            row.update(reboot=True, offline=True)
            row["warnings"].append(f"Цель перезагрузится: {ref} уменьшится до загрузки системы")
        if sdisk.get("table") == "dos":
            state.primary[sdisk["path"]] = state.primary.get(sdisk["path"], sdisk.get("primary", 0)) + 1
        return row
    row["reason"] = "Неизвестный выбор"
    return row


def _stream_reason(source: dict, tools: dict) -> str:
    """Чего цели не хватает, чтобы принять раздел из образа (распаковка, приём btrfs), или пусто."""
    stream = source.get("stream") or {}
    if not stream or not tools:
        return ""
    compression = stream.get("compression") or "none"
    if compression in ("zstd", "gzip") and not tools.get(compression):
        return f"На цели нет {compression}: раздел в образе сжат им"
    if stream.get("format") == "send" and not tools.get("btrfs"):
        return "На цели нет btrfs (btrfs-progs): раздел в образе сохранён потоком btrfs"
    return ""


def _merge_choices(source: dict, parts, state: _State) -> list[dict[str, Any]]:
    """Пункты «Скопировать файлы в ...»: существующие ФС цели, куда можно дописать файлы."""
    if source["kind"] != "fs" or source.get("image"):
        return []
    btrfs = source.get("btrfs") or {}
    nested = source["fstype"] == "btrfs" and bool(btrfs.get("subvolumes"))
    stream = (source.get("stream") or {}).get("format") or ""
    choices = []
    for disk, part in parts:
        fstype = part.get("fstype") or ""
        path = part["path"]
        if fstype not in SUPPORTED or path in state.used_parts or path in state.shrink:
            continue
        if disk.get("removable") or disk.get("ro") or part.get("extended") or part.get("holders"):
            continue
        mounts = list(part.get("mountpoints") or [])
        reason = ""
        if part.get("mounted_ro"):
            reason = "Раздел смонтирован только для чтения"
        elif part.get("system") or any(mount_blocked(m, LIVE_BLOCKED) for m in mounts):
            reason = f"Раздел работающей системы ({', '.join(mounts) or '/'}): файлы в него не копируются"
        elif part.get("avail") is None:
            reason = "Раздел не удалось прочитать при анализе"
        elif fstype == "btrfs" and part.get("btrfs_devices", 1) > 1:
            reason = "btrfs на нескольких устройствах"
        elif nested and fstype != "btrfs":
            reason = "В разделе источника есть подтома btrfs: файлы копируются только в btrfs"
        elif stream == "send" and fstype != "btrfs":
            reason = "Раздел в образе сохранён потоком btrfs: файлы копируются только в btrfs"
        choices.append({"value": f"merge:{path}", "enabled": not reason, "reason": reason,
                        "text": f"Скопировать файлы в {_part_text(part)}"})
    return choices


def _image_type(source: dict, disk: dict) -> str:
    """Тип нового раздела для копии образом: тип источника, если таблицы одного вида."""
    table = disk.get("table") or ("gpt" if disk.get("new_table") else "")
    if disk.get("new_table"):
        table = "gpt"
    if source.get("parttype") and source.get("table") == table:
        return "raw:" + str(source["parttype"])
    return "data" if (source.get("fstype") or "") in DATA_FS else "linux"


def _place_shrunk(rows: dict[str, dict], parts, state: _State) -> None:
    """Новые разделы на месте, освобождённом сжатием раздела цели, по порядку строк."""
    by_path = {p["path"]: p for _d, p in parts}
    for path, total in state.shrink.items():
        spart = by_path.get(path)
        if not total or spart is None:
            continue
        new_size = mib_down(int(spart.get("size") or 0) - total)
        cursor = int(spart.get("start") or 0) + new_size
        for row in rows.values():
            if row["action"] == "shrink" and row["shrink"] == path:
                row["start"] = cursor
                row["shrink_to"] = new_size
                row["shrink_number"] = int(spart.get("number") or 0)
                cursor += row["size"]


def offline_view(inspect: dict[str, Any]) -> dict[str, Any]:
    """Разметка цели, какой её увидит задание DNO Recovery: система не загружена, ни один раздел не подключён
    и не занят подкачкой, сеансов и программ на разделах нет. Строки fstab и роли разделов остаются: Recovery
    читает fstab установленной системы."""
    view = copy.deepcopy(inspect)
    for disk in view.get("disks") or []:
        for part in disk.get("partitions") or []:
            part.update(mountpoints=[], mounted_ro=False, swap_active=False, system=False)
            part.pop("users", None)
            part.pop("sessions", None)
    return view


def plan_all(sources: list[dict[str, Any]], targets: dict[str, dict[str, Any]],
             pins: dict[str, dict[str, str]] | None = None, allow_reboot: bool = False) -> dict[str, list[dict[str, Any]]]:
    pins = pins or {}
    return {iid: plan_target(sources, inspect, pins.get(iid) or {}, allow_reboot) for iid, inspect in targets.items()}


def fingerprint(inspect: dict[str, Any]) -> list:
    """Отпечаток разметки: диски, таблицы, разделы, их UUID, место и монтирования."""
    result = []
    for disk in inspect.get("disks") or []:
        parts = [[p.get("path"), (p.get("uuid") or "").lower(), int(p.get("start") or 0), int(p.get("size") or 0),
                  sorted(p.get("mountpoints") or [])] for p in disk.get("partitions") or []]
        result.append([disk.get("path"), disk.get("table_id") or "", int(disk.get("size") or 0), parts])
    return result


def plan_hash(source_iid: str, sources: list[dict[str, Any]], source_inspect: dict[str, Any],
              plans: dict[str, list[dict[str, Any]]], targets: dict[str, dict[str, Any]], recovery: bool = False) -> str:
    """recovery - план для заданий DNO Recovery (другой отпечаток, чем у такого же плана в системе)."""
    data = {
        "source": source_iid,
        "parts": [[s["key"], s["kind"], (s.get("uuid") or "").lower(), s["size"]] for s in sources],
        "source_fp": fingerprint(source_inspect),
        "targets": {iid: {"fp": fingerprint(targets[iid]),
                          "rows": [[r["key"], r["action"], r["choice"], r["device"], r["disk"], r["start"], r["size"],
                                    r["mount"]]
                                   for r in rows]}
                    for iid, rows in sorted(plans.items())},
    }
    if recovery:
        data["recovery_job"] = True
    text = json.dumps(data, ensure_ascii=False, sort_keys=True, separators=(",", ":"))
    return hashlib.sha256(text.encode("utf-8")).hexdigest()


def recovery_pins(rows: list[dict[str, Any]], mapping: dict[str, str]) -> dict[str, str]:
    """Выбор каждой строки плана (и точка подключения нового раздела) с путями этой загрузки цели: план в DNO
    Recovery строится заново по тем же выборам. mapping - прежний путь диска или раздела -> путь в Recovery."""
    pins: dict[str, str] = {}
    for row in rows:
        choice = str(row.get("choice") or "")
        kind, sep, rest = choice.partition(":")
        if sep and kind == "free":
            disk, _, origin = rest.rpartition(":")
            choice = f"free:{mapping.get(disk, disk)}:{origin}"
        elif sep:
            choice = f"{kind}:{mapping.get(rest, rest)}"
        pins[row["key"]] = choice or "skip"
        if row.get("action") in ("free", "shrink"):
            pins["mount:" + row["key"]] = row.get("mount") or ""
    return pins


def row_shape(row: dict[str, Any], mapping: dict[str, str] | None = None) -> list[Any]:
    """Что строка плана делает с разметкой цели (пути - через mapping): так план в DNO Recovery сверяется с
    подтверждённым в программе."""
    mapping = mapping or {}

    def path(value: Any) -> str:
        return mapping.get(str(value or ""), str(value or ""))

    return [row["key"], row["action"], path(row.get("device")), path(row.get("disk")), int(row.get("start") or 0),
            int(row.get("size") or 0), str(row.get("mount") or ""), path(row.get("shrink")),
            int(row.get("shrink_to") or 0), bool(row.get("image")), bool(row.get("swap"))]


def validate_against(inspect: dict[str, Any], fresh: dict[str, Any]) -> str:
    """Пустая строка - разметка цели не изменилась после анализа."""
    if fingerprint(inspect) != fingerprint(fresh):
        return "Разметка изменилась после анализа: повторите анализ"
    return ""


def steps_for(rows: list[dict[str, Any]], kinds: dict[str, str] | None = None) -> list[dict[str, Any]]:
    """Шаги prepare скрипта хоста по строкам плана одной цели."""
    kinds = kinds or {}
    steps: list[dict[str, Any]] = []
    tables = set()
    shrunk = set()
    for row in rows:
        if row["action"] not in ("replace", "free", "shrink"):
            continue
        if row["action"] == "free" and row.get("new_table") and row["disk"] not in tables:
            tables.add(row["disk"])
            steps.append({"do": "newtable", "disk": row["disk"]})
        if row["action"] == "shrink" and not row.get("offline") and row["shrink"] not in shrunk:
            shrunk.add(row["shrink"])
            step = {"device": row["shrink"], "disk": row["disk"], "number": row["shrink_number"],
                    "size": row["shrink_to"]}
            if (row.get("shrink_fstype") or "btrfs") == "btrfs":
                steps.append({"do": "shrink_btrfs", **step})
            else:
                steps.append({"do": "shrink_ext", "unmount": list(row.get("shrink_unmount") or []), **step})
    for row in rows:
        if row["action"] == "merge":
            steps.append({"do": "merge", "key": row["key"], "device": row["device"], "disk": row["disk"],
                          "fstype": row.get("target_fstype") or ""})
            continue
        if row["action"] not in ("replace", "free", "shrink"):
            continue
        common = {"key": row["key"], "fstype": "" if row["swap"] else row["fstype"], "label": row["label"],
                  "size": row["size"], "swap": row["swap"], "image": bool(row.get("image"))}
        if row["action"] == "replace":
            steps.append({"do": "replace", "device": row["device"], "old_uuid": row.get("old_uuid") or "",
                          "unmount": list(row.get("unmount") or []), "after_reboot": bool(row.get("reboot")),
                          "keep_uuid": bool(row.get("keep_uuid")), "fs_uuid": row.get("fs_uuid") or "", **common})
        else:
            steps.append({"do": "create", "disk": row["disk"], "start": row["start"], "name": row["name"],
                          "kind": kinds.get(row["key"]) or part_kind(row), "fs_uuid": row.get("fs_uuid") or "",
                          "partuuid": row.get("partuuid") or "", **common})
    return steps


def offline_for(rows: list[dict[str, Any]], inspect: dict[str, Any]) -> dict[str, list[dict[str, Any]]]:
    """Работа при перезагрузке цели: сжатие ext (раздел по UUID) и точки fstab, которые не подключать."""
    parts = {p["path"]: p for _d, p in _target_parts(inspect)}
    shrink: dict[str, dict[str, Any]] = {}
    hide = []
    for row in rows:
        if row["action"] == "shrink" and row.get("offline") and row["shrink"] not in shrink:
            part = parts.get(row["shrink"]) or {}
            shrink[row["shrink"]] = {"device": row["shrink"], "uuid": part.get("uuid") or "", "size": row["shrink_to"]}
        elif row["action"] == "replace" and row.get("reboot"):
            hide.append({"device": row["device"], "old_uuid": row.get("old_uuid") or "", "mounts": list(row.get("hide") or [])})
    return {"shrink": list(shrink.values()), "hide": hide}


def part_kind(row: dict[str, Any]) -> str:
    if row.get("image"):
        return row.get("part_type") or "linux"
    if row["swap"]:
        return "swap"
    if row["fstype"] == "vfat":
        return "efi" if row.get("role") == "efi" else "fat"
    return "linux"


# --- Диск целиком из образа -------------------------------------------------------------------

def disk_selection(inspect: dict[str, Any], image_disk: str) -> list[dict[str, Any]]:
    """Разделы диска образа, которые переносятся при восстановлении диска целиком: с данными и подкачка."""
    disk = next((d for d in inspect.get("disks") or [] if d.get("path") == image_disk), None)
    if disk is None:
        raise ValueError(f"В образе нет диска {image_disk}")
    selection = [{"key": p["key"]} for p in disk.get("partitions") or [] if p.get("available") or p.get("swap")]
    if not selection:
        raise ValueError(f"В образе нет разделов диска {image_disk}")
    return selection


def _disk_busy(disk: dict[str, Any]) -> str:
    """Почему диск цели нельзя разметить заново на работающей системе, или пустая строка."""
    if disk.get("ro"):
        return "Диск только для чтения"
    if disk.get("holders"):
        return "Диск используется целиком (LVM, RAID или device-mapper)"
    mounts, swaps, held = [], [], []
    for part in disk.get("partitions") or []:
        mounts += list(part.get("mountpoints") or [])
        if part.get("swap_active"):
            swaps.append(part["path"])
        if part.get("holders"):
            held.append(part["path"])
    bits = []
    if mounts:
        bits.append("подключены " + ", ".join(sorted(set(mounts))))
    if swaps:
        bits.append("подкачка " + ", ".join(swaps))
    if held:
        bits.append("используются " + ", ".join(held))
    if not bits:
        return ""
    return (f"На диске {disk['path']} {'; '.join(bits)}: диск целиком восстанавливается только с неподключёнными "
            "разделами (например, загрузив хост в DNO Recovery)")


# Что делать с местом, если диск цели больше диска образа: оставить как есть (свободное место в конце),
# растянуть последний раздел или распределить место между разделами данных пропорционально их размеру.
ALIGN_MODES = ("keep", "last", "spread")


def plan_disk(sources: list[dict[str, Any]], image: dict[str, Any], target: dict[str, Any], image_disk: str,
              target_disk: str, align: str = "keep", sizes: dict[str, int] | None = None,
              skip: set[str] | frozenset[str] = frozenset(),
              offline: bool = False) -> tuple[list[dict[str, Any]], dict[str, Any]]:
    """Диск образа целиком на диск цели: новая таблица того же вида, разделы на прежних местах с прежними
    номерами, типами, именами, PARTUUID и UUID ФС (их проверяет загрузка восстановленной системы).

    Ответ - строки плана (действие free, выбор "disk:<диск цели>") и сведения о диске для разметки и окна:
    {image, target, table, label_id, size, end, align, layout: [раздел образа: номер, место, тип, ключ или пусто у
    раздела без данных], remove: [разделы цели], reason, warnings}. Причина - восстановить нельзя; у занятого
    диска раскладка всё равно строится (показ плана), строки плана при этом без действия.

    align - как распорядиться местом, если диск цели больше нужного (ALIGN_MODES). Растягиваются только
    разделы, у которых ФС создаётся заново (файловое копирование): образы разделов, EFI, /boot и подкачка
    остаются как в образе. sizes - размеры таких разделов, заданные вручную (ключ - байты; от наименьшего
    размера данных до места диска), align раздаёт то, что осталось. skip - разделы образа, которые не
    восстанавливаются: их нет в sources, раздел создаётся пустым (skipped у записи layout; image_key записи -
    ключ раздела образа и у пропущенного).
    Записи layout несут пределы размера для окна: min_size, max_size, resizable.
    offline - разметка будет выполняться в DNO Recovery (задание): подключённые сейчас разделы не мешают.
    recovery в ответе - единственная причина отказа в том, что диск занят: восстановить можно заданием Recovery.
    """
    if align not in ALIGN_MODES:
        raise ValueError("Неизвестный способ выравнивания: " + str(align))
    src = next((d for d in image.get("disks") or [] if d.get("path") == image_disk), None) or {}
    disk = next((d for d in target.get("disks") or [] if d.get("path") == target_disk), None)
    info: dict[str, Any] = {"image": image_disk, "target": target_disk, "table": src.get("table") or "",
                            "label_id": "", "size": int((disk or {}).get("size") or 0), "end": 0, "layout": [],
                            "remove": [p["path"] for p in (disk or {}).get("partitions") or []],
                            "reason": "", "warnings": [], "align": align, "recovery": False}
    rows = [_new_row(source) for source in sources]
    growable: dict[str, int] = {}
    by_key = {row["key"]: row for row in rows}
    parts = sorted(src.get("partitions") or [], key=lambda p: (int(p.get("start") or 0), int(p.get("number") or 0)))
    table = info["table"]
    tools = target.get("tools") or {}

    def refuse(reason: str) -> tuple[list[dict[str, Any]], dict[str, Any]]:
        info["reason"] = reason
        for row in rows:
            row["reason"] = reason
        return rows, info

    if disk is None:
        return refuse(f"На цели нет диска {target_disk}")
    if not parts:
        return refuse(f"В образе нет разделов диска {image_disk}")
    if table not in ("gpt", "dos"):
        return refuse("Таблица разделов диска образа неизвестного вида")
    if table == "dos" and any(p.get("extended") or int(p.get("number") or 0) > 4 for p in parts):
        return refuse("Диск MBR с расширенным разделом целиком не восстанавливается: восстановите разделы по одному")
    sector = int(disk.get("sector") or 512)
    end = max(int(p.get("start") or 0) + int(p.get("size") or 0) for p in parts)
    info["end"] = end
    # Запасная копия GPT в конце диска занимает 33 сектора.
    need = end + (34 * sector if table == "gpt" else 0)
    if need > int(disk.get("size") or 0):
        return refuse(f"Диск {target_disk} ({size_text(disk.get('size'))}) меньше диска образа: разделам нужно "
                      f"не меньше {size_text(need)}")
    if any(int(p.get("start") or 0) % sector or int(p.get("size") or 0) % sector for p in parts):
        return refuse(f"Разделы образа не ложатся на секторы диска {target_disk} ({sector} байт)")
    uuids, partuuids = _target_ids(target, skip_disk=target_disk)
    disk_ids = {str(d.get("table_id") or "").lower() for d in target.get("disks") or [] if d.get("path") != target_disk}
    label_id = str(src.get("table_id") or "")
    if label_id and label_id.lower() not in disk_ids:
        info["label_id"] = label_id
    clashes = []
    empty = []
    for part in parts:
        key = part.get("key") or ""
        row = by_key.get(key)
        entry = {"number": int(part.get("number") or 0), "start": int(part.get("start") or 0),
                 "size": int(part.get("size") or 0), "type": part.get("type") or part.get("parttype") or "",
                 "name": part.get("partlabel") or "", "bootable": bool(part.get("bootable")), "partuuid": "",
                 "key": "", "fstype": part.get("fstype") or "", "label": part.get("label") or "",
                 "swap": bool(part.get("swap")), "image": False, "fs_uuid": "", "path": part.get("path") or "",
                 "skipped": False, "image_key": part.get("key") or ""}
        partuuid = str(part.get("partuuid") or "").lower()
        if table == "gpt" and partuuid:
            if partuuid in partuuids:
                clashes.append(f"PARTUUID {partuuid}")
            else:
                entry["partuuid"] = partuuid
        if row is None:
            entry["skipped"] = key in skip
            if not entry["skipped"]:
                empty.append(entry)
            info["layout"].append(entry)
            continue
        source = next(s for s in sources if s["key"] == key)
        blocked = _stream_reason(source, tools)
        tool = MKFS_TOOL.get("swap" if row["swap"] else source["fstype"] or "")
        if not blocked and not source.get("image") and tools and tool and not tools.get(tool):
            blocked = f"На цели нет {tool.replace('_', '.')}"
        if blocked:
            return refuse(f"{part.get('path') or key}: {blocked}")
        uuid = str(source.get("uuid") or "")
        if uuid and uuid.lower() in uuids:
            clashes.append(f"UUID {uuid}")
            uuid = ""
        row.update(action="free", choice=f"disk:{target_disk}", disk=target_disk, start=entry["start"],
                   size=entry["size"], number=entry["number"], new_table=True, fs_uuid=uuid,
                   partuuid=entry["partuuid"], part_type="raw:" + str(entry["type"]) if entry["type"] else "",
                   choices=[{"value": f"disk:{target_disk}", "enabled": True, "reason": "",
                             "text": f"Раздел {entry['number']} диска {target_disk}"}])
        entry.update(key=key, image=bool(source.get("image")), fs_uuid=uuid,
                     fstype="" if row["swap"] else source["fstype"] or "", label=source["label"] or "")
        if (not source.get("image") and not row["swap"] and (source["fstype"] or "") in MKFS_TOOL
                and (part.get("role") or "") not in ("efi", "boot")
                and str(part.get("parttype") or "").lower() != ESP_GUID):
            growable[key] = row["min_size"]
        info["layout"].append(entry)
    _align_disk(info, rows, growable, align, int(disk.get("size") or 0), sector, sizes)
    if info["remove"]:
        info["warnings"].append(f"Все разделы диска {target_disk} будут удалены вместе с данными: "
                                + ", ".join(info["remove"]))
    skipped = [e for e in info["layout"] if e.get("skipped")]
    if skipped:
        info["warnings"].append("Не восстанавливаются (создаются пустыми, без файловой системы): "
                                + ", ".join(f"{e['number']} ({e['path']})" for e in skipped))
    for entry in empty:
        info["warnings"].append(f"Раздел {entry['number']} ({entry['path'] or entry['type']}) не сохранён в образе: "
                                "он будет создан пустым")
    if clashes:
        info["warnings"].append("На других дисках цели уже есть " + ", ".join(clashes)
                                + ": эти разделы получат новые, ссылки на прежние нужно будет поправить")
    if not info["label_id"] and label_id:
        info["warnings"].append("Идентификатор таблицы разделов образа уже есть у другого диска цели: диск получит новый")
    if not any(p.get("role") == "efi" or str(p.get("parttype") or "").lower() == ESP_GUID for p in parts):
        info["warnings"].append("В образе нет раздела EFI: при загрузке в режиме BIOS загрузчик в начале диска "
                                "не восстанавливается, его нужно установить заново")
    free_tail = int(disk.get("size") or 0) - (info["end"] + (34 * sector if table == "gpt" else 0))
    if free_tail >= 64 * MIB:
        info["warnings"].append(f"После последнего раздела останется свободным {size_text(free_tail)}")
    # Занятый диск (подключённые разделы, подкачка) - причина, которая пройдёт после загрузки в Recovery:
    # раскладка остаётся в ответе, окно показывает диск после восстановления, а строки плана без действия.
    busy = "" if offline else _disk_busy(disk)
    if busy:
        info["reason"] = busy
        info["recovery"] = True
        rows = [dict(_new_row(source), reason=busy) for source in sources]
    return rows, info


def _align_disk(info: dict[str, Any], rows: list[dict[str, Any]], growable: dict[str, int], align: str,
                disk_size: int, sector: int, sizes: dict[str, int] | None = None) -> None:
    """Раздать место диска цели: сначала размеры, заданные вручную (sizes, ключ раздела образа - байты), затем
    оставшееся лишнее место по способу align. Меняет место и размер разделов в layout и строках и пишет в
    записи layout пределы размера (min_size, max_size, resizable) для окна.

    growable - разделы, которым можно менять размер (ФС создаётся заново), и их наименьший размер. Размер
    вручную ограничен этим наименьшим и местом диска: не поместившееся урезается.
    """
    tail = 34 * sector if info["table"] == "gpt" else 0
    layout = sorted(info["layout"], key=lambda e: e["start"])
    for entry in layout:
        entry.update(min_size=entry["size"], max_size=entry["size"], resizable=False)
    if not layout:
        return
    room = disk_size - tail - info["end"]
    shares: dict[str, int] = {}
    manual = []
    for entry in layout:
        want = (sizes or {}).get(entry["key"]) if entry["key"] in growable else None
        if want is None:
            continue
        lowest = max(MIB, mib_up(growable[entry["key"]]))
        delta = max(mib_down(int(want)), lowest) - entry["size"]
        delta = min(delta, mib_down(room)) if delta > 0 else max(delta, lowest - entry["size"])
        if delta:
            shares[entry["key"]] = delta
            room -= delta
        manual.append(entry["number"])
    extra = mib_down(room)
    grow = [e for e in layout if e["key"] in growable and e["key"] not in (sizes or {})]
    if align != "keep" and extra >= MIB:
        if align == "last":
            # Растягивается только физически последний раздел: остальные остаются на своих местах.
            if layout[-1] in grow:
                shares[layout[-1]["key"]] = shares.get(layout[-1]["key"], 0) + extra
            elif layout[-1]["key"] not in (sizes or {}):
                info["warnings"].append("Последний раздел образа нельзя растянуть (образ раздела, EFI, /boot или "
                                        "подкачка): место в конце диска останется свободным")
        elif not grow:
            if not manual:
                info["warnings"].append("Нет разделов, которые можно растянуть: место останется свободным")
        else:
            total = sum(e["size"] for e in grow)
            part = {e["key"]: mib_down(extra * e["size"] // total) for e in grow}
            # Остаток от округления - последнему из растягиваемых.
            part[grow[-1]["key"]] += extra - sum(part.values())
            for key, value in part.items():
                shares[key] = shares.get(key, 0) + value
    shift = 0
    by_key = {row["key"]: row for row in rows}
    grown = []
    for entry in layout:
        entry["start"] += shift
        delta = shares.get(entry["key"], 0)
        if delta:
            grown.append((entry, delta))
        entry["size"] += delta
        shift += delta
        row = by_key.get(entry["key"])
        if row is not None and entry["key"]:
            row["start"], row["size"] = entry["start"], entry["size"]
    info["end"] = max(e["start"] + e["size"] for e in layout)
    free = mib_down(disk_size - tail - info["end"])
    for entry in layout:
        if entry["key"] in growable:
            entry.update(min_size=max(MIB, mib_up(growable[entry["key"]])), max_size=entry["size"] + max(free, 0),
                         resizable=True)
    if grown:
        info["warnings"].append("Размеры разделов изменены: " + ", ".join(
            f"{e['number']} ({'+' if d > 0 else '-'}{size_text(abs(d))})" for e, d in grown))


def layout_shape(layout: list[dict[str, Any]]) -> list[list[Any]]:
    """Раскладка диска целиком для сверки (план в программе и в DNO Recovery, на других именах устройств):
    номер, начало, размер и раздел источника каждого раздела."""
    return sorted([int(e.get("number") or 0), int(e.get("start") or 0), int(e.get("size") or 0), str(e.get("key") or "")]
                  for e in layout)


def disk_steps(info: dict[str, Any]) -> list[dict[str, Any]]:
    """Шаг prepare скрипта хоста для восстановления диска целиком: вся таблица одной командой."""
    return [{"do": "layout", "disk": info["target"], "table": info["table"], "label_id": info.get("label_id") or "",
             "partitions": [dict(entry) for entry in info.get("layout") or []]}]
