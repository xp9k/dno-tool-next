"""Образы разделов «Клонирования разделов» на компьютере ядра.

Образ - папка, которую выбирает оператор: `dno-image.json` (описание: источник, диски, разделы,
их потоки) и по файлу на раздел - тот же поток, что источник отдаёт целям при переносе (tar,
кадры btrfs или образ раздела, сжатые zstd или gzip). Описание пишется последним: папка без него
образом не считается. Файлы создаются и читаются от имени пользователя программы
(`session_user.as_user`); внутри `as_user` только открытие, переименование и удаление.

FileSink и FileSource - концы потока для насоса `pump.relay` вместо каналов SSH: запись образа
(приёмник) и развёртывание из образа (источник).
"""

from __future__ import annotations

import hashlib
import json
import os
import re
import time
from pathlib import Path
from typing import Any

from core import session_user
from core.errors import Invalid, NotFound
from core.hosts.clone.remote import RemoteError

MANIFEST = "dno-image.json"
KIND = "dno-clone-image"
FORMAT = 1
FORMATS = ("tar", "send", "image")
COMPRESSIONS = ("zstd", "gzip", "none")
EXTENSIONS = {"tar": "tar", "send": "btrfs", "image": "img"}
SUFFIXES = {"zstd": ".zst", "gzip": ".gz", "none": ""}
READ = 256 * 1024
_UNSAFE = re.compile(r'[\\/:*?"<>|\x00-\x1f]+')
# Поля раздела, которые описание образа хранит (остальное в анализе источника - его состояние).
PART_FIELDS = ("key", "path", "number", "start", "size", "type", "parttype", "partlabel", "partuuid", "fstype",
               "label", "uuid", "fstab_mount", "role", "system", "used", "btrfs", "swap")


def folder_path(path: Any) -> Path:
    if not isinstance(path, str) or not path.strip():
        raise Invalid("Не выбрана папка образа")
    folder = Path(path.strip()).expanduser()
    if not folder.is_absolute():
        raise Invalid("Папка образа - полный путь")
    return folder


def image_id(folder: Path) -> str:
    """Источник «образ» в запросах плана и запуска: постоянный для папки."""
    key = os.path.normcase(os.path.abspath(str(folder)))
    return "image:" + hashlib.sha1(key.encode("utf-8")).hexdigest()[:16]


def check_folder(path: Any, owner: Any) -> dict[str, Any]:
    """Годится ли папка для нового образа: новая или пустая. Ответ для окна."""
    folder = folder_path(path)
    with session_user.as_user(owner):
        if (folder / MANIFEST).is_file():
            return {"ok": False, "exists": True, "image": True,
                    "reason": "В папке уже есть образ: выберите пустую или новую папку"}
        if folder.exists() and not folder.is_dir():
            return {"ok": False, "exists": True, "image": False, "reason": "Это файл, а не папка"}
        if folder.is_dir() and any(folder.iterdir()):
            return {"ok": False, "exists": True, "image": False,
                    "reason": "Папка не пуста: выберите пустую или новую папку"}
        return {"ok": True, "exists": folder.is_dir(), "image": False, "reason": ""}


def prepare_folder(path: Any, owner: Any) -> tuple[Path, bool]:
    """Папка нового образа (создаётся при необходимости); ответ - (папка, создана ли)."""
    folder = folder_path(path)
    state = check_folder(path, owner)
    if not state["ok"]:
        raise Invalid(state["reason"])
    with session_user.as_user(owner):
        created = not folder.exists()
        folder.mkdir(parents=True, exist_ok=True)
    return folder, created


def stream_name(index: int, part: dict[str, Any], fmt: str, compression: str) -> str:
    base = _UNSAFE.sub("_", os.path.basename(str(part.get("path") or part.get("key") or "part"))) or "part"
    return f"{index:02d}-{base}.{EXTENSIONS[fmt]}{SUFFIXES[compression]}"


def partition_record(part: dict[str, Any]) -> dict[str, Any]:
    record = {key: part.get(key) for key in PART_FIELDS if key in part}
    record["mountpoints"] = []
    if not record.get("fstab_mount"):
        record["fstab_mount"] = (part.get("mountpoints") or [""])[0]
    return record


def write_manifest(folder: Path, data: dict[str, Any], owner: Any) -> None:
    text = json.dumps(data, ensure_ascii=False, indent=1)
    with session_user.as_user(owner):
        partial = folder / (MANIFEST + ".part")
        with open(partial, "w", encoding="utf-8") as handle:
            handle.write(text)
        os.replace(partial, folder / MANIFEST)


def discard(folder: Path, names: list[str], created: bool, owner: Any) -> None:
    """Убрать файлы незаконченного образа (и папку, если её создал запуск)."""
    with session_user.as_user(owner):
        for name in names:
            for path in (folder / name, folder / (name + ".part")):
                try:
                    path.unlink()
                except OSError:
                    pass
        try:
            (folder / (MANIFEST + ".part")).unlink()
        except OSError:
            pass
        if created:
            try:
                folder.rmdir()
            except OSError:
                pass


def read_manifest(path: Any, owner: Any) -> tuple[Path, dict[str, Any]]:
    """Папка образа и проверенное описание; NotFound - в папке нет образа."""
    folder = folder_path(path)
    with session_user.as_user(owner):
        file = folder / MANIFEST
        if not file.is_file():
            raise NotFound(f"В папке нет образа ({MANIFEST}): {folder}")
        try:
            data = json.loads(file.read_text(encoding="utf-8"))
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
                if (not name or "/" in name or "\\" in name or name in (".", "..")
                        or stream.get("format") not in FORMATS or stream.get("compression") not in COMPRESSIONS):
                    raise Invalid(f"Описание образа повреждено: раздел {part.get('key')}")
                if not (folder / name).is_file():
                    raise Invalid(f"Нет файла раздела {part.get('key')}: {name}")
    return folder, data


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
        disks.append({"path": disk.get("path") or "", "model": disk.get("model") or "", "size": disk.get("size") or 0,
                      "table": disk.get("table") or "none", "table_id": disk.get("table_id") or "",
                      "usable": False, "reason": "Диск образа", "free": [], "partitions": parts})
    source = data.get("source") or {}
    return {"image": True, "hostname": source.get("hostname") or source.get("name") or "", "tools": {},
            "fstab_mounts": [], "addresses": [], "disks": disks}


def image_summary(folder: Path, data: dict[str, Any]) -> dict[str, Any]:
    parts = [p for d in data.get("disks") or [] for p in d.get("partitions") or []]
    return {"id": image_id(folder), "path": str(folder), "name": data.get("name") or folder.name,
            "created": data.get("created"), "source": data.get("source") or {},
            "partitions": len([p for p in parts if p.get("stream")]),
            "bytes": sum(int((p.get("stream") or {}).get("bytes") or 0) for p in parts),
            "inspect": image_inspect(data)}


class FileSink:
    """Приёмник насоса: поток раздела в файл образа (временный `.part`, при успехе - своё имя)."""

    def __init__(self, path: Path, owner: Any) -> None:
        self.path = path
        self.partial = path.with_name(path.name + ".part")
        self.owner = owner
        self.handle = None
        self.digest = hashlib.sha256()
        self.size = 0
        self.ready = False
        self.input_closed = False
        self.error = ""
        self.pending_bytes = 0
        self.last_send = time.monotonic()

    def start(self) -> "FileSink":
        try:
            with session_user.as_user(self.owner):
                self.handle = open(self.partial, "wb")
        except OSError as error:
            raise RemoteError(f"Файл образа не создан: {error}") from None
        self.ready = True
        return self

    def poll(self) -> bool:
        return False

    def queue(self, data: bytes) -> None:
        if self.error or self.handle is None or not data:
            return
        try:
            self.handle.write(data)
        except OSError as error:
            self.error = f"Запись образа: {error}"
            self._drop()
            return
        self.digest.update(data)
        self.size += len(data)
        self.last_send = time.monotonic()

    def pump_send(self) -> bool:
        return False

    def finish_input(self) -> None:
        if self.input_closed or self.error or self.handle is None:
            return
        try:
            self.handle.flush()
            os.fsync(self.handle.fileno())
            self.handle.close()
            with session_user.as_user(self.owner):
                os.replace(self.partial, self.path)
        except OSError as error:
            self.error = f"Запись образа: {error}"
            self._drop()
            return
        self.input_closed = True

    def exited(self) -> bool:
        return self.input_closed or bool(self.error)

    def result(self) -> dict[str, Any]:
        if self.error or not self.input_closed:
            raise RemoteError(self.error or "Запись образа не закончена")
        return {"bytes": self.size, "sha256": self.digest.hexdigest(), "file": self.path.name, "warnings": []}

    def error_text(self) -> str:
        return self.error

    def _drop(self) -> None:
        if self.handle is not None and not self.handle.closed:
            self.handle.close()
        with session_user.as_user(self.owner):
            try:
                self.partial.unlink()
            except OSError:
                pass

    def close(self) -> None:
        if not self.input_closed:
            self._drop()


class FileSource:
    """Источник насоса: файл раздела образа. Ход - в единицах занятого места раздела (scale), в конце
    файл сверяется с контрольной суммой описания: несовпадение - ошибка источника, цели её получат."""

    def __init__(self, path: Path, owner: Any, size: int, sha256: str = "", scale: int = 0) -> None:
        self.path = path
        self.owner = owner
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
        try:
            data = self.handle.read(min(limit, READ))
        except OSError as error:
            self.failure = f"Чтение образа: {error}"
            data = b""
        if data:
            self.digest.update(data)
            self.done += len(data)
            self.progress = (min(self.scale, self.done * self.scale // max(1, self.size)), self.scale)
            return data
        self.eof = True
        if not self.failure and self.size and self.done != self.size:
            self.failure = f"Файл образа {self.path.name} другого размера, чем в описании"
        elif not self.failure and self.sha256 and self.digest.hexdigest() != self.sha256:
            self.failure = f"Файл образа {self.path.name} повреждён: контрольная сумма не совпала"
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
