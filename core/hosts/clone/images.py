"""Образы разделов «Клонирования разделов» на компьютере ядра.

Образ - один файл (`.dnoimg`), который выбирает оператор: разделы или диск целиком (описание диска
с `whole` хранит все его разделы, у разделов без данных `stream` пустой). Внутри - архив tar (GNU): по члену на
сохранённый раздел (тот же поток, что источник отдаёт целям при переносе: tar, кадры btrfs или
образ раздела, сжатые zstd или gzip) и последним - описание `dno-image.json` (источник, диски,
разделы, их потоки с размером и sha256). Обычный tar-архиватор (tar, bsdtar, 7-Zip) читает файл и
достаёт из него поток любого раздела.

Запись идёт во временный `<файл>.part`: заголовок члена пишется заглушкой, после потока - на
месте с настоящим размером (размер в заголовке GNU в двоичном виде, длина заголовка всегда 512
байт); в конце описание, конец архива, fsync и переименование. Незаконченный файл образом не
становится, прежний образ с тем же именем заменяется только готовым. Файлы создаются и читаются
от имени пользователя программы (`session_user.as_user`); внутри `as_user` только открытие,
создание папок, переименование и удаление.

FileSink и FileSource - концы потока для насоса `pump.relay` вместо каналов SSH: запись раздела в
образ (приёмник) и развёртывание из образа (источник).
"""

from __future__ import annotations

import hashlib
import json
import os
import re
import tarfile
import time
from pathlib import Path
from typing import Any

from core import session_user
from core.errors import Invalid, NotFound
from core.hosts.clone.remote import RemoteError

MANIFEST = "dno-image.json"
EXTENSION = ".dnoimg"
KIND = "dno-clone-image"
FORMAT = 1
FORMATS = ("tar", "send", "image")
COMPRESSIONS = ("zstd", "gzip", "none")
EXTENSIONS = {"tar": "tar", "send": "btrfs", "image": "img"}
SUFFIXES = {"zstd": ".zst", "gzip": ".gz", "none": ""}
READ = 256 * 1024
BLOCK = tarfile.BLOCKSIZE
MANIFEST_MAX = 16 * 1024 * 1024
_UNSAFE = re.compile(r'[^A-Za-z0-9._+-]+')
# Поля раздела, которые описание образа хранит (остальное в анализе источника - его состояние).
PART_FIELDS = ("key", "path", "number", "start", "size", "type", "parttype", "partlabel", "partuuid", "fstype",
               "label", "uuid", "fstab_mount", "role", "system", "used", "btrfs", "swap", "bootable", "attrs")


def image_path(path: Any) -> Path:
    if not isinstance(path, str) or not path.strip():
        raise Invalid("Не выбран файл образа")
    file = Path(path.strip()).expanduser()
    if not file.is_absolute():
        raise Invalid("Файл образа - полный путь")
    return file


def image_id(path: Path) -> str:
    """Источник «образ» в запросах плана и запуска: постоянный для файла."""
    key = os.path.normcase(os.path.abspath(str(path)))
    return "image:" + hashlib.sha1(key.encode("utf-8")).hexdigest()[:16]


def check_file(path: Any, owner: Any) -> dict[str, Any]:
    """Годится ли путь для нового образа: нового файла нет или там прежний образ (он будет заменён)."""
    file = image_path(path)
    with session_user.as_user(owner):
        is_dir = file.is_dir()
        exists = file.exists()
        parent = next((p for p in file.parents if p.exists()), None)
        parent_ok = parent is None or parent.is_dir()
    if is_dir:
        return {"ok": False, "exists": True, "image": False, "reason": "Это папка: укажите имя файла образа"}
    if exists:
        try:
            read_manifest(str(file), owner)
        except (Invalid, NotFound, OSError):
            return {"ok": False, "exists": True, "image": False,
                    "reason": "Файл уже есть и это не образ: выберите другое имя"}
        return {"ok": True, "exists": True, "image": True, "reason": ""}
    if not parent_ok:
        return {"ok": False, "exists": False, "image": False, "reason": f"{parent} - файл, а не папка"}
    return {"ok": True, "exists": False, "image": False, "reason": ""}


def stream_name(index: int, part: dict[str, Any], fmt: str, compression: str) -> str:
    """Имя члена архива для потока раздела: только ASCII, короче предела имени tar."""
    base = _UNSAFE.sub("_", os.path.basename(str(part.get("path") or part.get("key") or "part"))).strip("._")
    return f"{index:02d}-{base[:60] or 'part'}.{EXTENSIONS[fmt]}{SUFFIXES[compression]}"


def partition_record(part: dict[str, Any]) -> dict[str, Any]:
    record = {key: part.get(key) for key in PART_FIELDS if key in part}
    record["mountpoints"] = []
    if not record.get("fstab_mount"):
        record["fstab_mount"] = (part.get("mountpoints") or [""])[0]
    return record


def _header(name: str, size: int, mtime: float) -> bytes:
    info = tarfile.TarInfo(name)
    info.size = size
    info.mtime = int(mtime)
    info.mode = 0o644
    info.type = tarfile.REGTYPE
    data = info.tobuf(tarfile.GNU_FORMAT, "utf-8", "strict")
    if len(data) != BLOCK:
        raise RemoteError(f"Имя потока в образе слишком длинное: {name}")
    return data


def _padding(size: int) -> bytes:
    return b"\0" * (-size % BLOCK)


class ImageWriter:
    """Файл нового образа: члены по одному (sink), затем finish(описание) или discard()."""

    def __init__(self, path: Path, owner: Any) -> None:
        self.path = path
        self.partial = path.with_name(path.name + ".part")
        self.owner = owner
        self.handle = None
        self.created: list[Path] = []
        self.active: FileSink | None = None

    def open(self) -> "ImageWriter":
        state = check_file(str(self.path), self.owner)
        if not state["ok"]:
            raise Invalid(state["reason"])
        try:
            with session_user.as_user(self.owner):
                missing = [p for p in self.path.parents if not p.exists()]
                self.path.parent.mkdir(parents=True, exist_ok=True)
                self.created = missing
                self.handle = open(self.partial, "wb")
        except OSError as error:
            raise RemoteError(f"Файл образа не создан: {error}") from None
        return self

    def sink(self, name: str) -> "FileSink":
        if self.handle is None or self.active is not None:
            raise RemoteError("Файл образа не готов к записи раздела")
        _header(name, 0, 0)
        return FileSink(self, name)

    def finish(self, manifest: dict[str, Any]) -> None:
        """Описание последним членом, конец архива, fsync и переименование в имя образа."""
        data = json.dumps(manifest, ensure_ascii=False, indent=1).encode("utf-8")
        try:
            self.handle.write(_header(MANIFEST, len(data), time.time()) + data + _padding(len(data)))
            self.handle.write(b"\0" * (2 * BLOCK))
            self.handle.flush()
            os.fsync(self.handle.fileno())
            self.handle.close()
            with session_user.as_user(self.owner):
                os.replace(self.partial, self.path)
        except OSError as error:
            raise RemoteError(f"Запись образа: {error}") from None

    def discard(self) -> None:
        """Убрать незаконченный файл (и папки, которые создал запуск)."""
        if self.handle is not None and not self.handle.closed:
            self.handle.close()
        with session_user.as_user(self.owner):
            try:
                self.partial.unlink()
            except OSError:
                pass
            for folder in self.created:
                try:
                    folder.rmdir()
                except OSError:
                    break


class FileSink:
    """Приёмник насоса: поток раздела - член архива образа. Заголовок пишется заглушкой и
    переписывается на месте после потока."""

    def __init__(self, writer: ImageWriter, name: str) -> None:
        self.writer = writer
        self.name = name
        self.handle = writer.handle
        self.header_at = 0
        self.digest = hashlib.sha256()
        self.size = 0
        self.ready = False
        self.input_closed = False
        self.error = ""
        self.pending_bytes = 0
        self.last_send = time.monotonic()

    def start(self) -> "FileSink":
        try:
            self.header_at = self.handle.tell()
            self.handle.write(_header(self.name, 0, 0))
        except OSError as error:
            raise RemoteError(f"Запись образа: {error}") from None
        self.writer.active = self
        self.ready = True
        return self

    def poll(self) -> bool:
        return False

    def queue(self, data: bytes) -> None:
        if self.error or not self.ready or not data:
            return
        try:
            self.handle.write(data)
        except OSError as error:
            self.error = f"Запись образа: {error}"
            return
        self.digest.update(data)
        self.size += len(data)
        self.last_send = time.monotonic()

    def pump_send(self) -> bool:
        return False

    def finish_input(self) -> None:
        if self.input_closed or self.error or not self.ready:
            return
        try:
            self.handle.write(_padding(self.size))
            end = self.handle.tell()
            self.handle.seek(self.header_at)
            self.handle.write(_header(self.name, self.size, time.time()))
            self.handle.seek(end)
        except OSError as error:
            self.error = f"Запись образа: {error}"
            return
        self.input_closed = True
        self.writer.active = None

    def exited(self) -> bool:
        return self.input_closed or bool(self.error)

    def result(self) -> dict[str, Any]:
        if self.error or not self.input_closed:
            raise RemoteError(self.error or "Запись образа не закончена")
        return {"bytes": self.size, "sha256": self.digest.hexdigest(), "file": self.name, "warnings": []}

    def error_text(self) -> str:
        return self.error

    def close(self) -> None:
        """Незаконченный член остаётся во временном файле: запуск всё равно его удалит."""


def _members(handle: Any, total: int) -> dict[str, tuple[int, int]]:
    """Члены архива образа: имя -> (начало данных, размер)."""
    out: dict[str, tuple[int, int]] = {}
    try:
        with tarfile.open(fileobj=handle, mode="r:") as archive:
            for info in archive:
                if info.isreg():
                    if info.offset_data + info.size > total:
                        raise Invalid(f"Файл образа обрезан: нет конца {info.name}")
                    out[info.name] = (info.offset_data, info.size)
    except tarfile.TarError:
        raise Invalid("Это не образ «Клонирования разделов»") from None
    return out


def read_manifest(path: Any, owner: Any) -> tuple[Path, dict[str, Any], dict[str, tuple[int, int]]]:
    """Файл образа, проверенное описание и члены архива; NotFound - файла нет."""
    file = image_path(path)
    with session_user.as_user(owner):
        if not file.is_file():
            raise NotFound(f"Нет файла образа: {file}")
        handle = open(file, "rb")
    with handle:
        members = _members(handle, os.fstat(handle.fileno()).st_size)
        if MANIFEST not in members:
            raise Invalid("Это не образ «Клонирования разделов»: нет описания")
        offset, size = members[MANIFEST]
        if size > MANIFEST_MAX:
            raise Invalid("Описание образа слишком большое")
        handle.seek(offset)
        try:
            data = json.loads(handle.read(size).decode("utf-8"))
        except (OSError, ValueError) as error:
            raise Invalid(f"Описание образа не читается: {error}") from None
    if not isinstance(data, dict) or data.get("kind") != KIND:
        raise Invalid("Это не образ «Клонирования разделов»")
    if data.get("format") != FORMAT:
        raise Invalid(f"Образ другой версии ({data.get('format')}): обновите программу")
    for disk in data.get("disks") or []:
        for part in disk.get("partitions") or []:
            stream = part.get("stream")
            if stream is None:
                continue
            name = str(stream.get("file") or "")
            if (not name or name == MANIFEST or stream.get("format") not in FORMATS
                    or stream.get("compression") not in COMPRESSIONS):
                raise Invalid(f"Описание образа повреждено: раздел {part.get('key')}")
            if name not in members:
                raise Invalid(f"В образе нет потока раздела {part.get('key')}: {name}")
            if members[name][1] != int(stream.get("bytes") or 0):
                raise Invalid(f"Поток раздела {part.get('key')} в образе другого размера, чем в описании")
    return file, data, members


def image_inspect(data: dict[str, Any]) -> dict[str, Any]:
    """Описание образа в виде анализа разметки источника: план и окно работают с ним как с хостом."""
    disks = []
    for disk in data.get("disks") or []:
        parts = []
        for part in disk.get("partitions") or []:
            stream = part.get("stream")
            item = dict(part)
            item.update(mountpoints=[], majmin="", holders=[], extended=False, swap_active=False, mounted_ro=False,
                        warnings=[])
            if part.get("swap"):
                item.update(available=False, swap=True, method="", reason="Раздел подкачки: на цели можно создать такой же")
            elif stream:
                item.update(available=True, method="image" if stream.get("format") == "image" else "file", reason="")
            else:
                item.update(available=False, method="", reason="Раздел не сохранён в образе")
            parts.append(item)
        # whole - образ диска целиком: описание хранит все его разделы, и те, что без данных.
        disks.append({"path": disk.get("path") or "", "model": disk.get("model") or "", "size": disk.get("size") or 0,
                      "table": disk.get("table") or "none", "table_id": disk.get("table_id") or "",
                      "sector": disk.get("sector") or 512, "whole": bool(disk.get("whole")),
                      "usable": False, "reason": "Диск образа", "free": [], "partitions": parts})
    source = data.get("source") or {}
    return {"image": True, "hostname": source.get("hostname") or source.get("name") or "", "tools": {},
            "fstab_mounts": [], "addresses": [], "disks": disks}


def image_summary(path: Path, data: dict[str, Any]) -> dict[str, Any]:
    parts = [p for d in data.get("disks") or [] for p in d.get("partitions") or []]
    return {"id": image_id(path), "path": str(path), "name": path.stem,
            "created": data.get("created"), "source": data.get("source") or {},
            "partitions": len([p for p in parts if p.get("stream")]),
            "bytes": sum(int((p.get("stream") or {}).get("bytes") or 0) for p in parts),
            "inspect": image_inspect(data)}


class FileSource:
    """Источник насоса: поток раздела - член архива образа (offset, size). Ход - в единицах
    занятого места раздела (scale), в конце поток сверяется с контрольной суммой описания:
    несовпадение - ошибка источника, цели её получат."""

    def __init__(self, path: Path, owner: Any, name: str, offset: int, size: int, sha256: str = "",
                 scale: int = 0) -> None:
        self.path = path
        self.owner = owner
        self.name = name
        self.offset = max(0, int(offset))
        self.size = max(0, int(size or 0))
        self.sha256 = sha256 or ""
        self.scale = max(1, int(scale or self.size or 1))
        self.handle = None
        self.digest = hashlib.sha256()
        self.done = 0
        self.ready = False
        self.eof = False
        self.failure = ""
        self.progress: tuple[int, int] | None = None

    def start(self) -> "FileSource":
        try:
            with session_user.as_user(self.owner):
                self.handle = open(self.path, "rb")
            self.handle.seek(self.offset)
        except OSError as error:
            raise RemoteError(f"Файл образа не открыт: {error}") from None
        self.ready = True
        self.progress = (0, self.scale)
        return self

    def poll(self) -> bool:
        return False

    def read(self, limit: int) -> bytes:
        if self.eof or self.handle is None:
            return b""
        left = self.size - self.done
        data = b""
        if left > 0:
            try:
                data = self.handle.read(min(limit, READ, left))
            except OSError as error:
                self.failure = f"Чтение образа: {error}"
        if data:
            self.digest.update(data)
            self.done += len(data)
            self.progress = (min(self.scale, self.done * self.scale // max(1, self.size)), self.scale)
            return data
        self.eof = True
        if not self.failure and self.done != self.size:
            self.failure = f"Образ {self.path.name}: поток {self.name} короче, чем в описании"
        elif not self.failure and self.sha256 and self.digest.hexdigest() != self.sha256:
            self.failure = f"Образ {self.path.name}: поток {self.name} повреждён, контрольная сумма не совпала"
        self.progress = (self.scale, self.scale)
        return b""

    def data_eof(self) -> bool:
        return self.eof

    def exited(self) -> bool:
        return self.eof

    def code(self) -> int:
        return 1 if self.failure else 0

    def error_text(self) -> str:
        return self.failure

    def close(self) -> None:
        if self.handle is not None and not self.handle.closed:
            self.handle.close()
