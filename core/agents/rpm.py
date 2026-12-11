"""Пакет RPM агента хоста `dno-agent` (noarch, один для МОС 12 и 13), собранный без rpmbuild.

Пакет входит в состав ядра обеих сборок (`core/agents/assets`, как RPM kmsvnc в `core/setup/assets`).
Мастер настройки передаёт его на хост и ставит dnf или rpm, окно
«Агенты хостов» сохраняет его для ручной установки, сборка RPM программы кладёт его рядом.
Байты зависят только от исходников и версии программы (время файлов и сборки постоянное, gzip
без времени), поэтому пакет в сборке совпадает с собранным заново (`check_core_bundle.py`).

Формат: заголовок (lead) 96 байт, заголовок подписи (размер, MD5, SHA-1 и SHA-256 заголовка),
основной заголовок (неизменяемая область, файлы через DIRNAMES/BASENAMES, SHA-256 файлов,
SHA-256 сжатого содержимого), содержимое - cpio newc с префиксом «./», сжатое gzip.

`python -m core.agents.rpm <каталог>` записывает пакет в каталог и печатает путь.
"""

from __future__ import annotations

import functools
import gzip
import hashlib
import struct
import sys
from dataclasses import dataclass
from pathlib import Path
from typing import Any

from core.agents.build_script import (
    CONFIG_DIR,
    PACKAGE,
    PACKAGE_COMMAND,
    PACKAGE_SCRIPT,
    PACKAGE_UNIT,
    STATE_DIR,
    agent_script,
    unit_text,
)

RELEASE = "1"
ARCH = "noarch"
# Время файлов и сборки: постоянное, чтобы пакет собирался в одинаковые байты.
BUILD_TIME = 1767225600

SUMMARY = "Агент хоста DNO Tool: адрес и MAC компьютера для ядра DNO Tool"
DESCRIPTION = """Агент хоста DNO Tool работает службой dno-agent.service и раз в такт
(по умолчанию 60 секунд) сообщает ядру DNO Tool имя компьютера и его
сетевые интерфейсы (MAC и адреса). Ядро помнит время последней связи и,
если у хоста это разрешено, обновляет его адрес и MAC.

После установки зарегистрируйте агента ключом из окна «Агенты хостов»:
  dno-agent enroll '<ключ>'
или положите ключ в /etc/dno-agent/enroll.key до установки пакета.
Агент, зарегистрированный ключом, ждёт одобрения оператором."""

WRAPPER = f"""#!/bin/sh
exec /usr/bin/python3 -I {PACKAGE_SCRIPT} "$@"
"""

POST_SCRIPT = """systemctl daemon-reload >/dev/null 2>&1 || :
if [ "$1" -eq 1 ]; then
    systemctl enable --now dno-agent.service >/dev/null 2>&1 || :
else
    systemctl try-restart dno-agent.service >/dev/null 2>&1 || :
fi
"""
PREUN_SCRIPT = """if [ "$1" -eq 0 ]; then
    systemctl disable --now dno-agent.service >/dev/null 2>&1 || :
fi
"""
POSTUN_SCRIPT = "systemctl daemon-reload >/dev/null 2>&1 || :\n"

# Зависимости: (имя, флаги, версия).
_LESS, _GREATER, _EQUAL, _RPMLIB = 0x02, 0x04, 0x08, 1 << 24
REQUIRES = [
    ("/bin/sh", 0, ""),
    ("python3", _GREATER | _EQUAL, "3.8"),
    ("rpmlib(CompressedFileNames)", _RPMLIB | _LESS | _EQUAL, "3.0.4-1"),
    ("rpmlib(FileDigests)", _RPMLIB | _LESS | _EQUAL, "4.6.0-1"),
    ("rpmlib(PayloadFilesHavePrefix)", _RPMLIB | _LESS | _EQUAL, "4.0-1"),
    ("systemd", 0, ""),
]

# Типы значений заголовка.
_INT16, _INT32, _STRING, _BIN, _STRING_ARRAY, _I18N = 3, 4, 6, 7, 8, 9
_ALIGN = {_INT16: 2, _INT32: 4}
_DIR, _FILE = 0o040000, 0o100000


@dataclass(frozen=True)
class Entry:
    path: str
    mode: int
    data: bytes = b""

    @property
    def is_dir(self) -> bool:
        return self.mode & 0o170000 == _DIR


def package_version() -> str:
    from protocol import __version__

    return __version__


def file_name(version: str | None = None) -> str:
    return f"{PACKAGE}-{version or package_version()}-{RELEASE}.{ARCH}.rpm"


def entries() -> list[Entry]:
    """Файлы и каталоги пакета (каталоги - только свои), по возрастанию пути."""
    items = [
        Entry(CONFIG_DIR, _DIR | 0o700),
        Entry(PACKAGE_COMMAND, _FILE | 0o755, WRAPPER.encode("utf-8")),
        Entry(PACKAGE_SCRIPT.rsplit("/", 1)[0], _DIR | 0o755),
        Entry(PACKAGE_SCRIPT, _FILE | 0o755, agent_script().encode("utf-8")),
        Entry(PACKAGE_UNIT, _FILE | 0o644, unit_text(PACKAGE_SCRIPT).encode("utf-8")),
        Entry(STATE_DIR, _DIR | 0o755),
    ]
    return sorted(items, key=lambda item: item.path)


def _cpio(items: list[Entry]) -> bytes:
    """Архив cpio newc (имена с «./»), как содержимое пакетов rpmbuild."""
    out = bytearray()

    def add(name: str, mode: int, data: bytes, ino: int, nlink: int) -> None:
        encoded = name.encode("utf-8") + b"\0"
        fields = (ino, mode, 0, 0, nlink, BUILD_TIME, len(data), 0, 0, 0, 0, len(encoded), 0)
        out.extend(b"070701" + b"".join(b"%08x" % value for value in fields) + encoded)
        out.extend(b"\0" * (-len(out) % 4))
        out.extend(data)
        out.extend(b"\0" * (-len(out) % 4))

    for index, item in enumerate(items, 1):
        add("." + item.path, item.mode, item.data, index, 2 if item.is_dir else 1)
    add("TRAILER!!!", 0, b"", 0, 1)
    return bytes(out)


class _Header:
    """Заголовок RPM с неизменяемой областью (region): записи по возрастанию тега."""

    def __init__(self, region_tag: int) -> None:
        self.region_tag = region_tag
        self.values: dict[int, tuple[int, bytes, int]] = {}

    def add(self, tag: int, kind: int, value: Any) -> None:
        if kind == _STRING:
            data, count = value.encode("utf-8") + b"\0", 1
        elif kind in (_STRING_ARRAY, _I18N):
            values = [value] if isinstance(value, str) else list(value)
            data, count = b"".join(item.encode("utf-8") + b"\0" for item in values), len(values)
        elif kind == _BIN:
            data, count = bytes(value), len(value)
        elif kind == _INT32:
            numbers = [value] if isinstance(value, int) else list(value)
            data, count = struct.pack(f">{len(numbers)}i", *numbers), len(numbers)
        elif kind == _INT16:
            numbers = list(value)
            data, count = struct.pack(f">{len(numbers)}H", *numbers), len(numbers)
        else:
            raise ValueError(kind)
        self.values[tag] = (kind, data, count)

    def build(self) -> bytes:
        index = []
        store = bytearray()
        for tag in sorted(self.values):
            kind, data, count = self.values[tag]
            store.extend(b"\0" * (-len(store) % _ALIGN.get(kind, 1)))
            index.append(struct.pack(">IIiI", tag, kind, len(store), count))
            store.extend(data)
        total = len(index) + 1
        # Хвост области: та же запись с отрицательным смещением, последние 16 байт данных.
        trailer_offset = len(store)
        store.extend(struct.pack(">IIiI", self.region_tag, _BIN, -16 * total, 16))
        region = struct.pack(">IIiI", self.region_tag, _BIN, trailer_offset, 16)
        head = b"\x8e\xad\xe8\x01\0\0\0\0" + struct.pack(">II", total, len(store))
        return head + region + b"".join(index) + bytes(store)


def build_package(version: str | None = None) -> bytes:
    version = version or package_version()
    items = entries()
    payload_raw = _cpio(items)
    payload = gzip.compress(payload_raw, compresslevel=9, mtime=0)

    dirnames: list[str] = []
    dirindexes, basenames = [], []
    for item in items:
        parent, base = item.path.rsplit("/", 1)
        parent += "/"
        if parent not in dirnames:
            dirnames.append(parent)
        dirindexes.append(dirnames.index(parent))
        basenames.append(base)

    header = _Header(63)
    header.add(100, _STRING_ARRAY, ["C"])  # HEADERI18NTABLE
    header.add(1000, _STRING, PACKAGE)
    header.add(1001, _STRING, version)
    header.add(1002, _STRING, RELEASE)
    header.add(1004, _I18N, SUMMARY)
    header.add(1005, _I18N, DESCRIPTION)
    header.add(1006, _INT32, BUILD_TIME)
    header.add(1007, _STRING, "dno-tool")  # BUILDHOST
    header.add(1009, _INT32, sum(len(item.data) for item in items))  # SIZE
    header.add(1014, _STRING, "Proprietary")
    header.add(1016, _I18N, "System/Configuration/Other")
    header.add(1020, _STRING, "https://github.com/xp9k/dno-tool-next")
    header.add(1021, _STRING, "linux")
    header.add(1022, _STRING, ARCH)
    header.add(1024, _STRING, POST_SCRIPT)
    header.add(1025, _STRING, PREUN_SCRIPT)
    header.add(1026, _STRING, POSTUN_SCRIPT)
    header.add(1028, _INT32, [len(item.data) for item in items])  # FILESIZES
    header.add(1030, _INT16, [item.mode for item in items])  # FILEMODES
    header.add(1033, _INT16, [0] * len(items))  # FILERDEVS
    header.add(1034, _INT32, [BUILD_TIME] * len(items))  # FILEMTIMES
    header.add(1035, _STRING_ARRAY, ["" if item.is_dir else hashlib.sha256(item.data).hexdigest() for item in items])
    header.add(1036, _STRING_ARRAY, [""] * len(items))  # FILELINKTOS
    header.add(1037, _INT32, [0] * len(items))  # FILEFLAGS
    header.add(1039, _STRING_ARRAY, ["root"] * len(items))
    header.add(1040, _STRING_ARRAY, ["root"] * len(items))
    header.add(1044, _STRING, f"{PACKAGE}-{version}-{RELEASE}.src.rpm")  # SOURCERPM: пакет двоичный
    header.add(1045, _INT32, [-1] * len(items))  # FILEVERIFYFLAGS
    header.add(1047, _STRING_ARRAY, [PACKAGE])  # PROVIDENAME
    header.add(1048, _INT32, [flags for _, flags, _ in REQUIRES])
    header.add(1049, _STRING_ARRAY, [name for name, _, _ in REQUIRES])
    header.add(1050, _STRING_ARRAY, [value for _, _, value in REQUIRES])
    header.add(1064, _STRING, "4.16.1")  # RPMVERSION
    header.add(1086, _STRING, "/bin/sh")  # POSTINPROG
    header.add(1087, _STRING, "/bin/sh")  # PREUNPROG
    header.add(1088, _STRING, "/bin/sh")  # POSTUNPROG
    header.add(1095, _INT32, [1] * len(items))  # FILEDEVICES
    header.add(1096, _INT32, list(range(1, len(items) + 1)))  # FILEINODES
    header.add(1097, _STRING_ARRAY, [""] * len(items))  # FILELANGS
    header.add(1112, _INT32, [_EQUAL])  # PROVIDEFLAGS
    header.add(1113, _STRING_ARRAY, [f"{version}-{RELEASE}"])  # PROVIDEVERSION
    header.add(1116, _INT32, dirindexes)
    header.add(1117, _STRING_ARRAY, basenames)
    header.add(1118, _STRING_ARRAY, dirnames)
    header.add(1124, _STRING, "cpio")
    header.add(1125, _STRING, "gzip")
    header.add(1126, _STRING, "9")
    header.add(5011, _INT32, [8])  # FILEDIGESTALGO: SHA-256
    header.add(5062, _STRING, "utf-8")  # ENCODING
    header.add(5092, _STRING_ARRAY, [hashlib.sha256(payload).hexdigest()])  # PAYLOADDIGEST
    header.add(5093, _INT32, [8])  # PAYLOADDIGESTALGO
    main = header.build()

    signature = _Header(62)
    signature.add(269, _STRING, hashlib.sha1(main).hexdigest())
    signature.add(273, _STRING, hashlib.sha256(main).hexdigest())
    signature.add(1000, _INT32, len(main) + len(payload))
    signature.add(1004, _BIN, hashlib.md5(main + payload).digest())
    signature.add(1007, _INT32, len(payload_raw))
    sig = signature.build()
    sig += b"\0" * (-len(sig) % 8)

    name = f"{PACKAGE}-{version}-{RELEASE}".encode("ascii")[:65]
    lead = (b"\xed\xab\xee\xdb" + struct.pack(">BBhh", 3, 0, 0, 0) + name.ljust(66, b"\0")
            + struct.pack(">hh", 1, 5) + b"\0" * 16)
    return lead + sig + main + payload


@functools.lru_cache(maxsize=1)
def _source_package() -> bytes:
    """При запуске из исходников пакет собирается один раз."""
    return build_package()


def bundled_package() -> tuple[str, bytes]:
    """Прочитать пакет из поставки и проверить его перед передачей на хост."""
    name = file_name()
    if not getattr(sys, "frozen", False):
        return name, _source_package()

    from _agent_package import SHA256  # type: ignore[import-not-found]  # Генерирует packaging/core_assets.py
    from core.errors import StorageError
    from core.setup.resources import asset_path

    path = asset_path(name)
    try:
        data = path.read_bytes()
    except OSError as error:
        raise StorageError(f"Не удалось прочитать пакет агента {path}") from error
    if hashlib.sha256(data).hexdigest() != SHA256:
        raise StorageError(f"Не совпала SHA-256 пакета агента {name}")
    return name, data


def write_package(directory: str | Path) -> Path:
    target = Path(directory) / file_name()
    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_bytes(build_package())
    return target


def main(argv: list[str]) -> int:
    if len(argv) != 1:
        sys.stderr.write("Использование: python -m core.agents.rpm <каталог>\n")
        return 2
    print(write_package(argv[0]))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
