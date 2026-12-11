"""Записи загрузки EFI: проверка изменений окна, шаги для хоста и восстановление записей.

Окно присылает желаемое состояние, а не очередь: список записей в порядке загрузки
({key, num, label, device, file, args, active, in_order}, у существующей записи key = num, у новой -
свой ключ), следующую загрузку (next - ключ записи или "") и задержку меню прошивки (timeout).
plan() сравнивает его с записями хоста (анализ efi-inspect) и собирает шаги efi-apply: создание
(efibootmgr -C, без места в порядке), включение и отключение, удаление, порядок, следующая загрузка,
задержка. Изменённая запись создаётся заново (у efibootmgr нет правки) и только потом удаляется
прежняя: сбой создания прежнюю запись не трогает.

rebuild() правит желаемое состояние по загрузчикам на разделах EFI: запись, которая ведёт на раздел,
которого нет, переходит на раздел EFI с тем же файлом; запись на файл, которого нет, - на загрузчик
той же папки; загрузчик ОС без записи (shim, GRUB, systemd-boot, rEFInd, Windows) получает новую.
"""

from __future__ import annotations

import hashlib
import json
import re
from typing import Any

from core.hosts.partitions.model import ModelError, size_text

NUM_RE = re.compile(r"^[0-9A-F]{4}$")
KEY_RE = re.compile(r"^[0-9A-Za-z_-]{1,32}$")
FILE_RE = re.compile(r"^\\[^\x00-\x1f\"]{1,500}$")
ARGS_RE = re.compile(r"^[\x20-\x7e]{0,1000}$")
LABEL_MAX = 100
ENTRIES_MAX = 128
ARCH = {"x86_64": "x64", "amd64": "x64", "aarch64": "aa64", "arm64": "aa64", "i686": "ia32", "i386": "ia32",
        "riscv64": "riscv64", "loongarch64": "loongarch64"}
# Загрузчики ОС в папке \EFI\<имя>\ по старшинству (shim запускает GRUB с проверкой подписи).
LOADERS = ("shim{a}.efi", "grub{a}.efi", "systemd-boot{a}.efi", "refind_{a}.efi")
WINDOWS = "\\efi\\microsoft\\boot\\bootmgfw.efi"
OTHER_REASON = "Запись указывает не на файл раздела (привод, сеть, встроенное ПО): её можно включать, " \
               "отключать, перемещать и удалять"


def normalize_file(value: Any) -> str:
    text = str(value or "").strip().replace("/", "\\")
    if text and not text.startswith("\\"):
        text = "\\" + text
    return re.sub(r"\\{2,}", r"\\", text)


def fingerprint(efi: dict[str, Any]) -> str:
    """Отпечаток записей хоста: окно применяет изменения только к тому, что видело."""
    data = {
        "order": efi.get("order") or [], "next": efi.get("next") or "", "timeout": efi.get("timeout"),
        "entries": [[e.get("num"), e.get("label"), e.get("attributes"), e.get("path_text"), e.get("args"),
                     e.get("device")] for e in efi.get("entries") or []],
        "esps": [[e.get("device"), e.get("partuuid")] for e in efi.get("esps") or []],
    }
    return hashlib.sha256(json.dumps(data, sort_keys=True, ensure_ascii=False).encode("utf-8")).hexdigest()[:32]


def _files(esp: dict[str, Any]) -> set[str] | None:
    """Пути файлов раздела в нижнем регистре (FAT не различает регистр); None - список неполон."""
    if esp.get("error") or esp.get("truncated"):
        return None
    return {str(f.get("path") or "").lower() for f in esp.get("files") or []}


def file_state(efi: dict[str, Any], device: str, path: str) -> bool | None:
    """Есть ли файл на разделе: True, False или None (раздел не прочитан)."""
    esp = next((e for e in efi.get("esps") or [] if e.get("device") == device), None)
    if esp is None:
        return None
    files = _files(esp)
    return None if files is None else normalize_file(path).lower() in files


def annotate(efi: dict[str, Any]) -> dict[str, Any]:
    """Пометки записей для окна: файла нет на разделе (missing), почему запись не правится (edit_reason)."""
    for entry in efi.get("entries") or []:
        state = file_state(efi, entry.get("device") or "", entry.get("file") or "") if entry.get("device") else None
        entry["missing"] = state is False
        entry["edit_reason"] = "" if entry.get("kind") == "file" else OTHER_REASON
    return efi


def _name(entry: dict[str, Any]) -> str:
    return "Boot%s «%s»" % (entry.get("num"), entry.get("label"))


def _text(value: Any, name: str, limit: int) -> str:
    if not isinstance(value, str):
        raise ModelError(f"{name}: нужна строка")
    if len(value) > limit:
        raise ModelError(f"{name}: не длиннее {limit} символов")
    return value


def _desired(desired: Any) -> list[dict[str, Any]]:
    if not isinstance(desired, dict):
        raise ModelError("Нужно состояние записей (объект)")
    items = desired.get("entries")
    if not isinstance(items, list) or len(items) > ENTRIES_MAX:
        raise ModelError("entries: нужен список записей")
    result = []
    keys = set()
    for raw in items:
        if not isinstance(raw, dict):
            raise ModelError("Запись - объект")
        key = str(raw.get("key") or "")
        if not KEY_RE.match(key) or key in keys:
            raise ModelError(f"Неверный или повторный ключ записи: {key}")
        keys.add(key)
        num = str(raw.get("num") or "").upper()
        if num and not NUM_RE.match(num):
            raise ModelError(f"Неверный номер записи: {num}")
        result.append({"key": key, "num": num, "label": _text(raw.get("label", ""), "label", 1000),
                       "device": _text(raw.get("device") or "", "device", 200),
                       "file": normalize_file(_text(raw.get("file") or "", "file", 1000)),
                       "args": _text(raw.get("args") or "", "args", 2000),
                       "active": raw.get("active", True) is not False, "in_order": raw.get("in_order", True) is not False})
    return result


def plan(efi: dict[str, Any], desired: Any) -> dict[str, Any]:
    """Шаги efi-apply для перехода от записей хоста к желаемому состоянию.

    Ответ: {ok, steps, lines, warnings, errors: [{key, text}], changed}.
    """
    items = _desired(desired)
    errors: list[dict[str, str]] = []
    warnings: list[str] = []
    if not efi.get("supported"):
        raise ModelError(efi.get("reason") or "Записи загрузки EFI недоступны")
    entries = {e["num"]: e for e in efi.get("entries") or []}
    esps = {e["device"]: e for e in efi.get("esps") or []}
    creates: list[dict[str, Any]] = []
    toggles: list[dict[str, Any]] = []
    deletes: list[dict[str, Any]] = []
    lines: list[str] = []
    refs: dict[str, str] = {}

    def fail(key: str, text: str) -> None:
        errors.append({"key": key, "text": text})

    for item in items:
        key, num = item["key"], item["num"]
        current = entries.get(num) if num else None
        if num and current is None:
            fail(key, f"Записи Boot{num} больше нет: обновите список")
            continue
        label = item["label"].strip()
        if current is not None:
            # Прошивка может дополнять название пробелами, а окно правки их обрезает.
            current_label = (current.get("label") or "").strip()
            changed = label != current_label or item["args"] != (current.get("args") or "")
            if current.get("kind") == "file":
                changed = changed or item["file"].lower() != normalize_file(current.get("file")).lower() \
                    or item["device"] != (current.get("device") or "")
            if not changed:
                refs[key] = num
                if item["active"] != bool(current.get("active")):
                    toggles.append({"do": "active", "ref": num, "active": item["active"],
                                    "text": "%s запись %s" % ("Включить" if item["active"] else "Отключить",
                                                              _name(current))})
                continue
            if current.get("kind") != "file":
                fail(key, OTHER_REASON)
                continue
            if current.get("args_binary") and item["args"] != (current.get("args") or ""):
                fail(key, "Двоичные данные записи не правятся")
                continue
        # Новая или изменённая запись: создаётся по разделу и файлу.
        if not label or len(label) > LABEL_MAX or re.search(r"[\x00-\x1f]", label):
            fail(key, f"Название - от 1 до {LABEL_MAX} символов без управляющих")
            continue
        device, path, args = item["device"], item["file"], item["args"]
        esp = esps.get(device)
        if esp is None:
            fail(key, "Выберите раздел EFI" if not device else f"Раздел {device} не найден среди разделов EFI")
            continue
        if esp.get("fstype") != "vfat":
            fail(key, f"На разделе {device} нет ФС FAT: прошивка не прочитает файл")
            continue
        if not FILE_RE.match(path) or "\\..\\" in path + "\\":
            fail(key, "Файл - путь от корня раздела, например \\EFI\\rosa\\shimx64.efi")
            continue
        binary = bool(current and current.get("args_binary"))
        if not binary and not ARGS_RE.match(args):
            fail(key, "Параметры загрузчика - только символы ASCII")
            continue
        if file_state(efi, device, path) is False:
            warnings.append(f"Файла {path} нет на разделе {device}: запись «{label}» не загрузится")
        ref = "new-" + key
        refs[key] = ref
        step = {"do": "create", "ref": ref, "label": label, "device": device, "disk": esp.get("disk") or "",
                "number": esp.get("number") or 0, "partuuid": esp.get("partuuid") or "", "file": path,
                "args": "" if binary else args}
        if current is None:
            step["text"] = f"Создать запись «{label}»: {path} на {device}"
        else:
            step["text"] = f"Изменить запись {_name(current)}: «{label}», {path} на {device} " \
                           "(запись создаётся заново с новым номером)"
            if binary:
                warnings.append(f"Двоичные данные записи {_name(current)} не переносятся в новую запись")
            deletes.append({"do": "delete", "ref": num, "text": f"Удалить прежнюю запись {_name(current)}"})
        creates.append(step)
        if not item["active"]:
            toggles.append({"do": "active", "ref": ref, "active": False, "text": f"Отключить запись «{label}»"})

    kept = {item["num"] for item in items if item["num"]}
    for num, entry in entries.items():
        if num not in kept:
            deletes.append({"do": "delete", "ref": num, "text": f"Удалить запись {_name(entry)}"})
            if num == efi.get("current"):
                warnings.append(f"Удаляется запись {_name(entry)}, с которой загружена система")

    if not efi.get("writable"):
        errors.append({"key": "", "text": efi.get("write_reason") or "Записи нельзя изменить"})

    steps: list[dict[str, Any]] = creates + toggles + deletes
    order = [refs[item["key"]] for item in items if item["in_order"] and item["key"] in refs]
    if order != list(efi.get("order") or []):
        names = {refs[item["key"]]: item["label"] for item in items if item["key"] in refs}
        steps.append({"do": "order", "order": order,
                      "text": "Порядок загрузки: " + (", ".join("«%s»" % names[r] for r in order) or "пустой")})
    active_order = [item for item in items if item["in_order"] and item["active"] and item["key"] in refs]
    if items and not active_order:
        warnings.append("В порядке загрузки нет включённых записей: компьютер может не загрузиться с диска")
    current_num = efi.get("current") or ""
    for item in items:
        if item["num"] and item["num"] == current_num and not item["active"]:
            warnings.append(f"Отключается запись «{item['label']}», с которой загружена система")

    next_key = str((desired or {}).get("next") or "")
    next_ref = ""
    if next_key:
        if next_key not in refs:
            errors.append({"key": next_key, "text": "Следующая загрузка - запись не из списка"})
        else:
            next_ref = refs[next_key]
    if next_ref != (efi.get("next") or ""):
        label = next((item["label"] for item in items if refs.get(item["key"]) == next_ref), "")
        steps.append({"do": "next", "ref": next_ref,
                      "text": f"Следующая загрузка (один раз): «{label}»" if next_ref else "Отменить следующую загрузку"})

    timeout = (desired or {}).get("timeout")
    if timeout is not None and timeout != efi.get("timeout"):
        if type(timeout) is not int or not 0 <= timeout <= 65535:
            errors.append({"key": "", "text": "Задержка меню прошивки - от 0 до 65535 секунд"})
        else:
            steps.append({"do": "timeout", "seconds": timeout, "text": f"Задержка меню прошивки: {timeout} с"})

    for index, step in enumerate(steps):
        step["index"] = index
        lines.append(step["text"])
    unique: list[str] = []
    for text in warnings:
        if text not in unique:
            unique.append(text)
    return {"ok": not errors, "steps": steps, "lines": lines, "warnings": unique, "errors": errors,
            "changed": bool(steps)}


def loaders(esp: dict[str, Any], arch: str) -> list[dict[str, str]]:
    """Загрузчики ОС на разделе: {dir, file, label}; резервный \\EFI\\BOOT\\ не считается."""
    suffix = ARCH.get(arch or "", "x64")
    folders: dict[str, dict[str, str]] = {}
    found = []
    for item in esp.get("files") or []:
        path = str(item.get("path") or "")
        parts = path.strip("\\").split("\\")
        if path.lower() == WINDOWS:
            found.append({"dir": parts[1], "file": path, "label": "Windows Boot Manager"})
        if len(parts) == 3 and parts[0].lower() == "efi" and parts[1].lower() not in ("boot", "microsoft"):
            folders.setdefault(parts[1], {})[parts[2].lower()] = path
    for folder in sorted(folders, key=str.lower):
        names = folders[folder]
        for pattern in LOADERS:
            path = names.get(pattern.format(a=suffix), "")
            if path:
                found.append({"dir": folder, "file": path, "label": folder})
                break
    return found


def _folder(path: str) -> str:
    parts = normalize_file(path).lower().strip("\\").split("\\")
    return "\\".join(parts[:2]) if len(parts) >= 3 and parts[0] == "efi" else ""


def rebuild(efi: dict[str, Any], desired: Any) -> dict[str, Any]:
    """Желаемое состояние с исправленными и новыми записями по загрузчикам разделов EFI.

    Ответ: {entries, notes, changed}; next и timeout окно оставляет своими.
    """
    items = _desired(desired)
    if not efi.get("supported"):
        raise ModelError(efi.get("reason") or "Записи загрузки EFI недоступны")
    entries = {e["num"]: e for e in efi.get("entries") or []}
    esps = [e for e in efi.get("esps") or [] if e.get("fstype") == "vfat" and _files(e) is not None]
    found = {e["device"]: loaders(e, efi.get("arch") or "") for e in esps}
    notes: list[str] = []
    changed = False
    for item in items:
        current = entries.get(item["num"]) if item["num"] else None
        if current is not None and current.get("kind") != "file":
            continue
        if not item["file"]:
            continue
        lower = item["file"].lower()
        # Раздела записи нет на хосте: тот же файл на одном из разделов EFI.
        if item["device"] not in {e["device"] for e in efi.get("esps") or []}:
            esp = next((e for e in esps if lower in (_files(e) or set())), None)
            if esp is not None:
                notes.append(f"Запись «{item['label']}» вела на раздел, которого нет: теперь {item['file']} "
                             f"на {esp['device']}")
                item["device"] = esp["device"]
                changed = True
            continue
        # Файла нет: загрузчик той же папки на том же разделе.
        if file_state(efi, item["device"], item["file"]) is False:
            folder = _folder(item["file"])
            candidates = found.get(item["device"], []) if folder else []
            loader = next((entry for entry in candidates if _folder(entry["file"]) == folder), None)
            if loader is not None:
                notes.append(f"Запись «{item['label']}»: файла {item['file']} нет, теперь {loader['file']}")
                item["file"] = loader["file"]
                changed = True
    keys = {item["key"] for item in items}
    counter = 1
    for esp in esps:
        covered = {_folder(item["file"]) for item in items if item["device"] == esp["device"] and item["file"]}
        for loader in found.get(esp["device"], []):
            if _folder(loader["file"]) in covered:
                continue
            while f"rb{counter}" in keys:
                counter += 1
            key = f"rb{counter}"
            keys.add(key)
            position = len([i for i in items if i["in_order"]])
            items.insert(position, {"key": key, "num": "", "label": loader["label"], "device": esp["device"],
                                    "file": loader["file"], "args": "", "active": True, "in_order": True})
            covered.add(_folder(loader["file"]))
            notes.append(f"Новая запись «{loader['label']}»: {loader['file']} на {esp['device']} "
                         f"({size_text(esp.get('size'))})")
            changed = True
    if not changed:
        notes.append("Записи соответствуют загрузчикам на разделах EFI: менять нечего")
    return {"entries": items, "notes": notes, "changed": changed}
