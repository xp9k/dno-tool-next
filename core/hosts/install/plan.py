"""Место для образа установки на хосте: свободное место диска (новый раздел), место в конце раздела,
который уменьшается (данные остаются; btrfs - и подключённый, в том числе системный),
несмонтированный раздел, который перезаписывается целиком, или раздел, куда этот образ уже записан
раньше (запись пропускается: UUID образа сверяет и хост перед пунктом загрузки). Выбор окна
проверяется по анализу разметки хоста."""

from __future__ import annotations

import copy
from typing import Any

from core.hosts.partitions import model

MIB = 1024 * 1024
GIB = 1024 * MIB
# Запас раздела после уменьшения сверх его минимального размера.
SHRINK_SPARE = GIB
# Точки, которые на работающей системе не отключить: раздел с ними уменьшается только в режиме обслуживания.
LIVE_BLOCKED = ("/", "/usr", "/var", "/tmp")
EXT_FS = ("ext2", "ext3", "ext4")
# Разделы, без которых хост не загрузит установщик: их перезаписывать нельзя.
KEEP_ROLES = ("system", "efi", "boot")
PART_NAME = "dno-install"
ESP_TYPES = ("c12a7328-f81f-11d2-ba4b-00a0c93ec93b", "ef", "0xef")


def size_text(value: int) -> str:
    return model.size_text(int(value))


def iso_bytes(size: int) -> int:
    """Размер раздела под образ: образ, выровненный по 1 МиБ."""
    return (int(size) + MIB - 1) // MIB * MIB


def partition_reason(part: dict[str, Any], need: int) -> str:
    """Почему раздел нельзя перезаписать образом (пусто - можно)."""
    if part.get("mountpoints"):
        return "Раздел подключён (%s)" % ", ".join(part["mountpoints"])
    if part.get("swap_active"):
        return "Раздел подкачки включён"
    if part.get("holders"):
        return "Раздел используется (LVM, RAID или шифрование)"
    if part.get("extended"):
        return "Расширенный раздел"
    role = part.get("role") or ("efi" if str(part.get("type") or part.get("parttype") or "").lower() in ESP_TYPES
                                else "")
    if role in KEEP_ROLES:
        return {"system": "Системный раздел", "efi": "Раздел EFI: без него хост не загрузит установщик",
                "boot": "Раздел /boot: без него хост не загрузит установщик"}[role]
    point = part.get("fstab_mount") or ""
    if point in ("/", "/boot", "/boot/efi", "/efi", "/usr", "/var"):
        return "Раздел %s из /etc/fstab: без него хост не загрузит установщик" % point
    if int(part.get("size") or 0) < need:
        return "Меньше образа (нужно %s)" % size_text(need)
    return ""


def layout(inspect: dict[str, Any]) -> list[dict[str, Any]]:
    """Разметка хоста в виде редактора разделов: диски со свободным местом и причинами."""
    return model.simulate(inspect, [])["disks"]


def written_choice(disk: dict[str, Any], part: dict[str, Any], size: int, iso_uuid: str,
                   images: dict[str, Any] | None = None) -> dict[str, Any] | None:
    """Раздел с образом, записанным раньше: найденный на хосте (images: раздел -> install_iso.IsoInfo) или
    ISO 9660 с UUID выбранного файла. None - раздел не такой."""
    if part.get("fstype") != "iso9660":
        return None
    image = (images or {}).get(part["path"])
    uuid = str(part.get("uuid") or "").lower()
    same = bool(iso_uuid) and uuid == iso_uuid.lower()
    if image is None and not same:
        return None
    reason = ""
    if part.get("mountpoints"):
        reason = "Раздел подключён (%s)" % ", ".join(part["mountpoints"])
    elif image is not None and image.error:
        reason = image.error
    elif image is None and size and int(part.get("size") or 0) < int(size):
        reason = "Раздел меньше образа: образ записан не целиком"
    label = image.label if image is not None else ""
    item = {"key": "written:" + part["path"], "kind": "written", "disk": disk["path"], "device": part["path"],
            "start": int(part.get("start") or 0), "size": int(part.get("size") or 0), "same": same,
            "label": label, "live_size": image.live_size if image is not None else 0,
            "text": "Загрузка с раздела %s: образ %s(%s)" % (part["path"], "«%s» " % label if label else "",
                                                         size_text(int(part.get("size") or 0))),
            "reason": reason, "warning": "" if reason else "Образ не записывается заново, раздел не меняется"}
    if image is not None and image.installer is not None:
        item["installer"] = image.installer.title
    return item


def choices(inspect: dict[str, Any], size: int, disks: list[dict[str, Any]] | None = None,
            iso_uuid: str = "", images: dict[str, Any] | None = None) -> list[dict[str, Any]]:
    """Места для образа: {key, kind (written, free, shrink, partition), disk, device, start, size, text, reason,
    warning}; у свободного места два варианта: начало (free:) и конец (free_end:, end) области; written - раздел,
    с образом, записанным раньше (найденный на хосте или с UUID iso_uuid; такие места идут первыми). size 0 -
    файла образа нет: только разделы с образом."""
    need = iso_bytes(size)
    items: list[dict[str, Any]] = []
    disks = layout(inspect) if disks is None else disks
    for disk in disks:
        for part in disk.get("partitions") or []:
            written = written_choice(disk, part, size, iso_uuid, images)
            if written:
                items.append(written)
    if not size:
        return items
    for disk in disks:
        disk_reason = disk.get("reason") or ("" if disk.get("table") in ("gpt", "dos")
                                             else "На диске нет таблицы разделов")
        for region in disk.get("free") or []:
            start, length = int(region["start"]), int(region["size"])
            reason = (disk_reason or region.get("create")
                      or ("" if length >= need else "Меньше образа (нужно %s)" % size_text(need)))
            items.append({"key": "free:%s:%d" % (disk["path"], start), "kind": "free", "disk": disk["path"],
                          "device": "", "start": start, "size": length, "end": False,
                          "text": "Начало свободного места %s на %s" % (size_text(length), disk["path"]),
                          "reason": reason, "warning": ""})
            # Тот же раздел образа в конце области: начало остаётся свободным (например, для новой системы).
            # Свободные области выровнены по 1 МиБ, размер образа тоже.
            items.append({"key": "free_end:%s:%d" % (disk["path"], start), "kind": "free", "disk": disk["path"],
                          "device": "", "start": start + max(length - need, 0), "size": length, "end": True,
                          "text": "Конец свободного места %s на %s" % (size_text(length), disk["path"]),
                          "reason": reason, "warning": ""})
        for part in disk.get("partitions") or []:
            if part.get("extended"):
                continue
            shrink = shrink_choice(disk, part, need, disk_reason)
            if shrink:
                items.append(shrink)
            reason = disk_reason or partition_reason(part, need)
            what = part.get("fstype") or "без ФС"
            if part.get("label"):
                what += ", метка «%s»" % part["label"]
            warning = "" if reason else "Данные раздела %s пропадут" % part["path"]
            if not reason and part.get("fstab_mount"):
                warning += "; строка /etc/fstab для %s останется" % part["fstab_mount"]
            items.append({"key": part["path"], "kind": "partition", "disk": disk["path"], "device": part["path"],
                          "start": int(part.get("start") or 0), "size": int(part.get("size") or 0),
                          "text": "Раздел %s (%s, %s)" % (part["path"], size_text(int(part.get("size") or 0)), what),
                          "reason": reason, "warning": warning})
    return items


def shrink_choice(disk: dict[str, Any], part: dict[str, Any], need: int, disk_reason: str) -> dict[str, Any] | None:
    """Место в конце раздела, который уменьшается на размер образа (None - уменьшать не о чем)."""
    if part.get("swap_active") or str(part.get("type_key") or "") in ("efi", "bios") or part.get("role") in ("efi", "boot"):
        return None
    if not part.get("fstype") or int(part.get("size") or 0) <= need:
        return None
    actions = part.get("actions") or {}
    info = actions.get("resize_info") or {}
    size = int(part["size"])
    new_size = (size - need) // MIB * MIB
    reason = disk_reason or actions.get("resize") or ""
    points = list(part.get("mountpoints") or [])
    offline = False
    min_size = int(info.get("min_size") or 0)
    # Подключённый ext2/3/4 на лету не уменьшается: установка сама отключает его на время уменьшения.
    ext_live = bool(points) and part.get("fstype") in EXT_FS
    if not reason and (not info.get("shrink") or ext_live):
        if ext_live:
            blocked = [p for p in points if p in LIVE_BLOCKED]
            if blocked:
                reason = ("Раздел %s (%s) на работающей системе не уменьшить: уменьшите его в режиме обслуживания "
                          "редактора разделов" % (part["path"], ", ".join(blocked)))
            elif not part.get("fstab_mount"):
                reason = "Подключённый раздел без строки /etc/fstab: отключите его в редакторе разделов"
            elif part.get("used") is None:
                reason = "Занятое место раздела неизвестно"
            else:
                # Раздел на время отключается (сеансы его пользователей завершаются) и подключается обратно.
                offline = True
                min_size = int(int(part["used"]) * 1.1)
        else:
            reason = "Раздел %s не уменьшается" % (part.get("fstype") or "")
    if not reason and new_size < min_size + SHRINK_SPARE:
        reason = "В разделе мало свободного места (нужно %s сверх занятого)" % size_text(need + SHRINK_SPARE)
    start = int(part.get("start") or 0)
    warning = "" if reason else "Раздел %s уменьшится на %s, данные останутся" % (part["path"], size_text(need))
    if offline and not reason:
        warning += "; на время уменьшения %s отключится, сеансы его пользователей завершатся" % ", ".join(points)
    last = max(int(p.get("start") or 0) for p in disk.get("partitions") or [part]) == start
    return {"key": "shrink:" + part["path"], "kind": "shrink", "disk": disk["path"], "device": part["path"],
            "start": start + new_size, "size": need, "new_size": new_size, "offline": offline,
            "points": points if offline else [], "last": last,
            "text": "Конец %s %s (%s, раздел станет %s)" % ("диска: раздел" if last else "раздела", part["path"],
                                                          part.get("fstype"), size_text(new_size)),
            "reason": reason, "warning": warning}


def resolve(inspect: dict[str, Any], target: Any, size: int, iso_uuid: str = "",
            images: dict[str, Any] | None = None) -> dict[str, Any]:
    """Проверить выбор окна {key}: {kind, device, disk, operations (очередь редактора для нового раздела)};
    ошибка - model.ModelError."""
    key = target.get("key") if isinstance(target, dict) else None
    if not isinstance(key, str) or not key:
        raise model.ModelError("Не выбрано место для образа")
    item = next((i for i in choices(inspect, size, iso_uuid=iso_uuid, images=images) if i["key"] == key), None)
    if item is None:
        raise model.ModelError("Места %s на хосте нет: обновите разметку" % key)
    if item["reason"]:
        raise model.ModelError(item["reason"])
    if item["kind"] == "written":
        return {"kind": "written", "device": item["device"], "disk": item["disk"], "operations": []}
    if item["kind"] == "partition":
        return {"kind": "partition", "device": item["device"], "disk": item["disk"], "operations": []}
    disk = next(d for d in inspect["disks"] if d["path"] == item["disk"])
    operations = []
    checked_inspect = inspect
    if item["kind"] == "shrink":
        part = next(p for p in disk.get("partitions") or [] if p["path"] == item["device"])
        operations.append({"op": "resize", "part": item["device"], "start": int(part["start"]),
                           "size": item["new_size"]})
        if item.get("offline"):
            # Очередь проверяется на разметке с отключённым разделом: так он будет уменьшаться.
            checked_inspect = copy.deepcopy(inspect)
            for raw_disk in checked_inspect.get("disks") or []:
                for raw in raw_disk.get("partitions") or []:
                    if raw.get("path") == item["device"]:
                        raw["mountpoints"] = []
    op = {"op": "create", "id": "iso", "disk": item["disk"], "start": item["start"], "size": iso_bytes(size),
          "fstype": ""}
    if disk.get("table") == "gpt":
        op["name"] = PART_NAME
    operations.append(op)
    checked = model.simulate(checked_inspect, operations)
    if not checked["ok"]:
        bad = next(o for o in checked["operations"] if o["error"])
        raise model.ModelError(bad["error"])
    return {"kind": item["kind"], "device": item["device"] if item["kind"] == "shrink" else "", "disk": item["disk"],
            "start": item["start"], "size": iso_bytes(size), "operations": operations, "steps": checked["steps"],
            "unmount": item["device"] if item.get("offline") else ""}
