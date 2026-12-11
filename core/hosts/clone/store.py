"""Хранилище образов: одна папка на компьютере ядра с файлами .dnoimg.

Папка - параметр `directory` раздела `[images]` (машинный), пустое значение - `<данные ядра>/images`.
Ядро само ведёт список: обходит папку (вложенные папки до MAX_DEPTH), читает описание каждого образа
(кэш по пути, размеру и времени изменения) и отдаёт сведения для окон и для консоли DNO Recovery.
Файлы образа ссылаются относительным путём внутри папки: консоль хоста не может назвать файл вне неё.
"""

from __future__ import annotations

import logging
import os
import threading
from pathlib import Path
from typing import Any, Callable

from core.errors import CoreError, Invalid, NotFound
from core.hosts.clone import images

log = logging.getLogger(__name__)

SUBDIR = "images"
MAX_DEPTH = 4
MAX_ITEMS = 1000


class ImageStore:
    def __init__(self, settings: Callable[[], dict[str, Any]], base: Path | str) -> None:
        self._settings = settings
        self._base = Path(base)
        self._lock = threading.Lock()
        # путь -> (размер, mtime, описание или ошибка)
        self._cache: dict[str, tuple[int, int, dict[str, Any] | str]] = {}

    def directory(self) -> Path:
        section = self._settings().get("images") or {}
        value = str(section.get("directory") or "").strip() if isinstance(section, dict) else ""
        path = Path(value).expanduser() if value else self._base / SUBDIR
        return path if path.is_absolute() else self._base / path

    def info(self) -> dict[str, Any]:
        folder = self.directory()
        return {"directory": str(folder), "exists": folder.is_dir()}

    def _files(self, folder: Path) -> list[Path]:
        found: list[Path] = []

        def walk(path: Path, depth: int) -> None:
            try:
                entries = sorted(os.scandir(path), key=lambda e: e.name.lower())
            except OSError:
                return
            for entry in entries:
                if len(found) >= MAX_ITEMS:
                    return
                if entry.name.startswith("."):
                    continue
                try:
                    if entry.is_dir(follow_symlinks=False):
                        if depth < MAX_DEPTH:
                            walk(Path(entry.path), depth + 1)
                    elif entry.is_file() and entry.name.lower().endswith(images.EXTENSION):
                        found.append(Path(entry.path))
                except OSError:
                    continue

        walk(folder, 1)
        return found

    def _describe(self, file: Path) -> dict[str, Any] | str:
        try:
            stat = file.stat()
        except OSError as error:
            return str(error)
        key = str(file)
        with self._lock:
            cached = self._cache.get(key)
        if cached and cached[0] == stat.st_size and cached[1] == stat.st_mtime_ns:
            return cached[2]
        try:
            _path, data, _members = images.read_manifest(str(file), None)
            value: dict[str, Any] | str = data
        except (CoreError, OSError) as error:
            value = str(error)
        with self._lock:
            self._cache[key] = (stat.st_size, stat.st_mtime_ns, value)
        return value

    def items(self) -> list[dict[str, Any]]:
        """Образы папки, новые сверху; нечитаемые файлы - с причиной в `error`."""
        folder = self.directory()
        out = []
        for file in self._files(folder) if folder.is_dir() else []:
            data = self._describe(file)
            item: dict[str, Any] = {"path": str(file), "rel": file.relative_to(folder).as_posix(), "name": file.stem}
            try:
                item["file_size"] = file.stat().st_size
            except OSError:
                item["file_size"] = 0
            if isinstance(data, str):
                item.update(error=data, created="", source={}, partitions=[], bytes=0)
            else:
                parts = []
                for disk in data.get("disks") or []:
                    for part in disk.get("partitions") or []:
                        stream = part.get("stream") or {}
                        if not stream:
                            continue
                        parts.append({"key": part.get("key") or "", "path": part.get("path") or "",
                                      "fstype": part.get("fstype") or "", "label": part.get("label") or "",
                                      "mount": part.get("fstab_mount") or "", "size": int(part.get("size") or 0),
                                      "used": part.get("used"), "role": part.get("role") or "",
                                      "bytes": int(stream.get("bytes") or 0),
                                      "method": "image" if stream.get("format") == "image" else "file"})
                item.update(error="", created=data.get("created") or "", source=data.get("source") or {},
                            partitions=parts, bytes=sum(p["bytes"] for p in parts))
            out.append(item)
        out.sort(key=lambda i: (i["created"] or "", i["rel"]), reverse=True)
        with self._lock:
            known = {i["path"] for i in out}
            for key in [k for k in self._cache if k not in known]:
                del self._cache[key]
        return out

    def resolve(self, rel: Any) -> Path:
        """Файл образа по относительному пути внутри папки хранилища (запрос консоли хоста)."""
        if not isinstance(rel, str) or not rel or "\\" in rel or rel.startswith("/"):
            raise Invalid("Неверное имя образа")
        folder = self.directory().resolve()
        file = (folder / rel).resolve()
        if folder not in file.parents or not file.name.lower().endswith(images.EXTENSION):
            raise Invalid("Образ вне хранилища")
        if not file.is_file():
            raise NotFound("Образа больше нет в хранилище")
        return file
