"""Проверка сборки Windows: значок программы вшит в исполняемые файлы.

  python packaging/check_exe_icon.py dno-tool.exe dno-core.exe

Сравнивает набор размеров значка файла с client/assets/icons/favicon.ico. Без значка проводник и
диспетчер задач показывают обычный значок exe, а PyInstaller и rc молчат: проверка нужна в сборке.
"""

from __future__ import annotations

import struct
import sys
from pathlib import Path

import pefile

ICON = Path(__file__).resolve().parents[1] / "client" / "assets" / "icons" / "favicon.ico"


def icon_sizes(data: bytes, entry: int) -> list[tuple[int, int, int]]:
    """Размеры значков из заголовка ico (entry=16 байт) или RT_GROUP_ICON (entry=14 байт)."""
    count = struct.unpack("<H", data[4:6])[0]
    sizes = []
    for index in range(count):
        width, height, _, _, _, bits = struct.unpack("<BBBBHH", data[6 + entry * index:6 + entry * index + 8])
        sizes.append((width or 256, height or 256, bits))
    return sizes


def exe_icon_sizes(path: Path) -> list[tuple[int, int, int]]:
    pe = pefile.PE(str(path))
    for resource in getattr(pe, "DIRECTORY_ENTRY_RESOURCE", None).entries if hasattr(pe, "DIRECTORY_ENTRY_RESOURCE") else []:
        if resource.id == pefile.RESOURCE_TYPE["RT_GROUP_ICON"]:
            group = resource.directory.entries[0].directory.entries[0].data.struct
            return icon_sizes(pe.get_data(group.OffsetToData, group.Size), 14)
    return []


def main(paths: list[str]) -> int:
    expected = icon_sizes(ICON.read_bytes(), 16)
    failed = False
    for name in paths:
        actual = exe_icon_sizes(Path(name))
        status = "ok" if actual == expected else "НЕТ ЗНАЧКА" if not actual else "ЧУЖОЙ ЗНАЧОК"
        print(f"{Path(name).name}: {status} ({len(actual)} размеров, нужно {len(expected)})")
        failed |= actual != expected
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
