"""Архивы папок пользователей на компьютере оператора: имена, описания, список, удаление.

Архив - `<каталог>/<хост>/<пользователь>_<ГГГГММДД-ЧЧММСС>.tar.gz` (tar с правами, ACL и
расширенными атрибутами, пути от домашнего каталога: `./Документы/...`), рядом описание
`<то же имя>.json` (хост, пользователь, время, объёмы). Файлы создаются от имени
пользователя программы (`session_user.as_user`): ядро от root не оставляет в его каталогах
файлов root. Внутри `as_user` только открытие, переименование и удаление файлов.
"""

from __future__ import annotations

import json
import os
import re
import time
import zlib
from pathlib import Path
from typing import Any

from core import session_user
from core.errors import Invalid, NotFound

SUFFIX = ".tar.gz"
_UNSAFE = re.compile(r'[\\/:*?"<>|\x00-\x1f]+')


def safe_name(text: str, fallback: str = "host") -> str:
    """Имя каталога или файла из имени хоста или пользователя (без запрещённых символов)."""
    cleaned = _UNSAFE.sub("_", text or "").strip(" .")
    return cleaned[:80] or fallback


def check_directory(directory: str) -> Path:
    if not isinstance(directory, str) or not directory.strip():
        raise Invalid("Не выбран каталог архивов")
    path = Path(directory).expanduser()
    if not path.is_absolute():
        raise Invalid("Каталог архивов - полный путь")
    return path


def check_archive(path: str) -> Path:
    if not isinstance(path, str) or not path.endswith(SUFFIX):
        raise Invalid("Архив - файл .tar.gz")
    archive = Path(path)
    if not archive.is_absolute():
        raise Invalid("Архив - полный путь")
    return archive


def sidecar(archive: Path) -> Path:
    return archive.with_name(archive.name[: -len(SUFFIX)] + ".json")


class ArchiveWriter:
    """Новый архив: временный файл `.part`, при успехе - имя архива и описание."""

    def __init__(self, directory: Path, host: str, user: str, owner: Any) -> None:
        self.owner = owner
        stamp = time.strftime("%Y%m%d-%H%M%S")
        self.folder = directory / safe_name(host)
        self.path = self.folder / f"{safe_name(user, 'user')}_{stamp}{SUFFIX}"
        self.partial = self.path.with_name(self.path.name + ".part")
        self.handle = None
        self.size = 0
        # Проверка потока gzip на лету: обрыв при передаче не должен дать «готовый» архив.
        self._check = zlib.decompressobj(16 + zlib.MAX_WBITS)

    def open(self):
        with session_user.as_user(self.owner):
            self.folder.mkdir(parents=True, exist_ok=True)
            index = 2
            while self.path.exists() or self.partial.exists():
                stem = self.path.name[: -len(SUFFIX)].rsplit("~", 1)[0]
                self.path = self.folder / f"{stem}~{index}{SUFFIX}"
                self.partial = self.path.with_name(self.path.name + ".part")
                index += 1
            self.handle = open(self.partial, "wb")
        return self

    def write(self, data: bytes) -> None:
        assert self.handle is not None
        self.handle.write(data)
        self.size += len(data)
        if not self._check.eof:
            try:
                self._check.decompress(data)
            except zlib.error:
                raise OSError("архив повреждён при передаче") from None

    def commit(self, meta: dict[str, Any]) -> str:
        assert self.handle is not None
        if not self._check.eof:
            raise OSError("архив передан не полностью")
        self.handle.close()
        meta = {**meta, "archive_bytes": self.size, "created": time.time(), "file": self.path.name}
        with session_user.as_user(self.owner):
            os.replace(self.partial, self.path)
            sidecar(self.path).write_text(json.dumps(meta, ensure_ascii=False, indent=1), encoding="utf-8")
        return str(self.path)

    def discard(self) -> None:
        if self.handle is not None and not self.handle.closed:
            self.handle.close()
        with session_user.as_user(self.owner):
            try:
                self.partial.unlink()
            except OSError:
                pass


def open_archive(path: str, owner: Any) -> tuple[Any, int, dict[str, Any]]:
    """Открыть архив для чтения от имени пользователя: файл, размер, описание."""
    archive = check_archive(path)
    with session_user.as_user(owner):
        if not archive.is_file():
            raise NotFound(f"Архив не найден: {archive}")
        handle = open(archive, "rb")
        try:
            meta = json.loads(sidecar(archive).read_text(encoding="utf-8"))
        except (OSError, ValueError):
            meta = {}
    return handle, archive.stat().st_size, meta if isinstance(meta, dict) else {}


def list_archives(directory: str, owner: Any) -> list[dict[str, Any]]:
    """Архивы каталога (два уровня: каталог хоста и файлы), новые первыми."""
    root = check_directory(directory)
    items: list[dict[str, Any]] = []
    with session_user.as_user(owner):
        if not root.is_dir():
            return []
        for archive in sorted(root.glob(f"*/*{SUFFIX}")) + sorted(root.glob(f"*{SUFFIX}")):
            try:
                meta = json.loads(sidecar(archive).read_text(encoding="utf-8"))
            except (OSError, ValueError):
                meta = {}
            meta = meta if isinstance(meta, dict) else {}
            stat = archive.stat()
            items.append({
                "path": str(archive),
                "host": str(meta.get("host") or archive.parent.name),
                "host_iid": str(meta.get("host_iid") or ""),
                "user": str(meta.get("user") or archive.name.split("_", 1)[0]),
                "created": float(meta.get("created") or stat.st_mtime),
                "archive_bytes": stat.st_size,
                "source_bytes": meta.get("source_bytes") if isinstance(meta.get("source_bytes"), int) else None,
                "skip_cache": bool(meta.get("skip_cache", True)),
            })
    items.sort(key=lambda item: item["created"], reverse=True)
    return items


def delete_archives(paths: list[Any], owner: Any) -> int:
    count = 0
    for value in paths:
        archive = check_archive(value)
        with session_user.as_user(owner):
            if archive.is_file():
                archive.unlink()
                count += 1
            try:
                sidecar(archive).unlink()
            except OSError:
                pass
    return count
