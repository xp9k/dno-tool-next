"""Импорт списка компьютеров из comp-cab-setup.

Формат источника: словарь «ключ -> запись» либо список записей; запись содержит
`hostname`, `name`, `mac_address`, `cabinet` и учётные данные, которые сознательно НЕ
переносятся (пароли хранятся только в учётных данных ядра). Текстовый формат - адрес в строке.
"""

from __future__ import annotations

import json
import os
import re
from pathlib import Path
from typing import Any

from core.errors import Invalid

MAX_FILE_BYTES = 8 * 1024**2
_MAC_RE = re.compile(r"^[0-9A-Fa-f]{2}([:-][0-9A-Fa-f]{2}){5}$")

# Каталоги, где comp-cab-setup хранит данные (текущий и устаревший).
CANDIDATE_DIRS = ("~/.teacher_control", "~/.teacher_config")
CANDIDATE_FILES = ("hosts.json", "setup_hosts.json")


def find_default_files() -> list[str]:
    """Существующие файлы хостов comp-cab-setup в домашнем каталоге."""
    found = []
    for directory in CANDIDATE_DIRS:
        for name in CANDIDATE_FILES:
            path = Path(os.path.expanduser(directory)) / name
            if path.is_file():
                found.append(str(path))
    return found


def parse_comp_cab(raw: bytes) -> dict[str, Any]:
    """Дерево в формате hosts.json: папки по кабинетам, затем хосты без кабинета.

    Результат: {"tree": [...], "count": int, "skipped": [str], "cabinets": int}.
    """
    if len(raw) > MAX_FILE_BYTES:
        raise Invalid("Файл слишком большой")
    text = raw.decode("utf-8-sig", errors="replace")
    try:
        data: Any = json.loads(text)
    except ValueError:
        data = [
            {"hostname": line.strip()}
            for line in text.splitlines()
            if line.strip() and not line.lstrip().startswith("#")
        ]
    if isinstance(data, dict) and isinstance(data.get("hosts"), (dict, list)):
        data = data["hosts"]
    records = list(data.values()) if isinstance(data, dict) else data
    if not isinstance(records, list):
        raise Invalid("Неизвестный формат файла хостов")

    skipped: list[str] = []
    seen: set[str] = set()
    by_cabinet: dict[str, list[dict]] = {}
    loose: list[dict] = []
    for record in records:
        if not isinstance(record, dict):
            continue
        host = str(record.get("hostname") or "").strip()
        name = str(record.get("name") or "").strip() or host
        if not host:
            skipped.append(name or "(без имени)")
            continue
        if host.casefold() in seen:
            skipped.append(f"{name}: дубликат {host}")
            continue
        seen.add(host.casefold())
        device: dict[str, Any] = {"name": name, "host": host}
        mac = str(record.get("mac_address") or "").strip()
        if _MAC_RE.match(mac):
            device["mac_address"] = mac.replace("-", ":").lower()
        cabinet = str(record.get("cabinet") or "").strip()
        (by_cabinet.setdefault(cabinet, []) if cabinet else loose).append(device)

    tree: list[Any] = [{cab: devices} for cab, devices in sorted(by_cabinet.items())]
    tree.extend(loose)
    return {
        "tree": tree,
        "count": sum(len(v) for v in by_cabinet.values()) + len(loose),
        "skipped": skipped,
        "cabinets": len(by_cabinet),
    }
