"""Параметры ядра в файле config.conf (INI): один читаемый файл с нужными разделами.

Каждый раздел верхнего уровня (ssh, network, display, web, nodes, camera, ...) - раздел INI,
параметры - строки `ключ=значение`. Значения верхнего уровня без раздела (theme, icon_theme,
expand, kaomoji_enabled) - в разделе [General]. Ключ storage раздела [core] (выбор места хранения
в config.conf пользователя) в документ настроек не входит: его читает клиент до подключения к ядру,
а запись раздела [core] его не стирает.

Значение - литерал JSON (число, true/false, null, список, объект, строка в кавычках) или
просто строка: `port=22`, `strict_host_checking=false`, `locale=ru_RU.UTF-8`,
`host_captions=["name", "host"]`. Строка, похожая на литерал JSON, и строка с пробелами по краям
пишутся в кавычках. Строки, начинающиеся с `#` или `;`, - комментарии.

Запись построчная: меняются только записываемые разделы, остальное (чужие разделы, комментарии,
порядок) остаётся как есть; файл заменяется целиком (временный файл + os.replace). Секреты
в параметрах лежат в защищённом виде (`core.secrets`), как и раньше.
"""

from __future__ import annotations

import contextlib
import json
import logging
import os
import re
import threading
from collections.abc import Callable
from pathlib import Path
from typing import Any, ContextManager

from core.errors import StorageError

log = logging.getLogger(__name__)

FILE_NAME = "config.conf"
GENERAL = "General"
# Разделы файла, которые не принадлежат документу настроек ядра: состояние клиента (разделы [ui] и
# [ui.<группа>]: вид окон и др.), их пишет клиент.
FOREIGN_SECTIONS = frozenset({"ui"})
FOREIGN_PREFIX = "ui."
# Ключи разделов документа, которые ему не принадлежат: выбор места хранения ([core] storage).
FOREIGN_KEYS: dict[str, frozenset[str]] = {"core": frozenset({"storage"})}


def is_foreign(name: str) -> bool:
    return name in FOREIGN_SECTIONS or name.startswith(FOREIGN_PREFIX)


def is_foreign_key(section: str, key: str) -> bool:
    return key in FOREIGN_KEYS.get(section, ())
_NAME = re.compile(r"^[^\s=\[\]#;][^=\[\]\r\n]*$")
# Раздел, чьи ключи нельзя записать строками INI, хранится одним ключом.
_WHOLE = "__json__"


def _looks_like_json(text: str) -> bool:
    try:
        json.loads(text)
    except ValueError:
        return False
    return True


def encode_value(value: Any) -> str:
    """Значение -> текст после `=`."""
    if isinstance(value, str):
        if value != value.strip() or "\n" in value or "\r" in value or (value and _looks_like_json(value)):
            return json.dumps(value, ensure_ascii=False)
        return value
    return json.dumps(value, ensure_ascii=False)


def decode_value(text: str) -> Any:
    """Текст после `=` -> значение (литерал JSON или строка)."""
    text = text.strip()
    if not text:
        return ""
    try:
        return json.loads(text)
    except ValueError:
        return text


def _valid_name(name: str) -> bool:
    return bool(_NAME.match(name)) and name != GENERAL and not is_foreign(name)


def parse(text: str) -> dict[str, Any]:
    """Текст файла -> документ настроек (раздел -> значение)."""
    document: dict[str, Any] = {}
    section: str | None = None
    # Разделы, где встретились только чужие ключи: в документе их нет.
    foreign_only: set[str] = set()
    for line in text.splitlines():
        stripped = line.strip()
        if not stripped or stripped[0] in "#;":
            continue
        if stripped.startswith("[") and stripped.endswith("]"):
            section = stripped[1:-1].strip()
            if section != GENERAL and not is_foreign(section) and section not in document:
                document[section] = {}
                if section in FOREIGN_KEYS:
                    foreign_only.add(section)
            continue
        key, separator, raw = stripped.partition("=")
        if not separator or section is None:
            continue
        key = key.strip()
        if section == GENERAL:
            document[key] = decode_value(raw)
        elif is_foreign(section) or is_foreign_key(section, key):
            continue
        elif key == _WHOLE:
            document[section] = decode_value(raw)
            foreign_only.discard(section)
        elif isinstance(document.get(section), dict):
            document[section][key] = decode_value(raw)
            foreign_only.discard(section)
    for name in foreign_only:
        if document.get(name) == {}:
            del document[name]
    return document


def _foreign_lines(name: str | None, lines: list[str]) -> list[str]:
    """Строки чужих ключей блока раздела (их запись раздела сохраняет)."""
    if name not in FOREIGN_KEYS:
        return []
    kept = []
    for line in lines[1:]:
        text = line.strip()
        if text and text[0] not in "#;" and "=" in text and is_foreign_key(name, text.partition("=")[0].strip()):
            kept.append(line)
    return kept


def _section_lines(name: str, value: Any) -> list[str]:
    if isinstance(value, dict) and any(is_foreign_key(name, key) for key in value):
        raise StorageError(f"Ключ раздела [{name}] не принадлежит настройкам ядра")
    if isinstance(value, dict) and all(isinstance(key, str) and _NAME.match(key) for key in value):
        return [f"[{name}]", *(f"{key}={encode_value(item)}" for key, item in value.items())]
    return [f"[{name}]", f"{_WHOLE}={json.dumps(value, ensure_ascii=False)}"]


def _blocks(lines: list[str]) -> list[tuple[str | None, list[str]]]:
    """Строки файла -> блоки (имя раздела, строки блока); заголовок - первая строка блока."""
    blocks: list[tuple[str | None, list[str]]] = [(None, [])]
    for line in lines:
        stripped = line.strip()
        if stripped.startswith("[") and stripped.endswith("]"):
            blocks.append((stripped[1:-1].strip(), [line]))
        else:
            blocks[-1][1].append(line)
    return blocks


def apply_changes(text: str, changes: dict[str, Any], deleted: list[str] | tuple[str, ...] = ()) -> str:
    """Новый текст файла: записанные разделы заменены, удалённые убраны, остальное - как было."""
    newline = "\r\n" if "\r\n" in text else "\n"
    blocks = _blocks(text.splitlines())
    general_changes = {key: value for key, value in changes.items() if not isinstance(value, dict)}
    section_changes = {key: value for key, value in changes.items() if isinstance(value, dict)}
    removed = set(deleted) | set(general_changes) | set(section_changes)
    for key in removed:
        if not isinstance(key, str) or not _valid_name(key):
            raise StorageError(f"Имя параметра «{key}» нельзя записать в {FILE_NAME}")
    result: list[tuple[str | None, list[str]]] = []
    general_seen = False
    foreign: dict[str, list[str]] = {}
    for name, lines in blocks:
        if name in removed and name is not None:
            foreign.setdefault(name, []).extend(_foreign_lines(name, lines))
    for name, lines in blocks:
        if name == GENERAL:
            general_seen = True
            kept = [lines[0]]
            for line in lines[1:]:
                text_line = line.strip()
                if text_line and text_line[0] not in "#;" and "=" in text_line \
                        and text_line.partition("=")[0].strip() in removed:
                    continue
                kept.append(line)
            kept += [f"{key}={encode_value(value)}" for key, value in general_changes.items()]
            result.append((name, kept))
        elif name in removed:
            # Раздел удаляется, но его чужие ключи (выбор места хранения) остаются.
            if foreign.get(name) and name not in section_changes:
                result.append((name, [lines[0], *foreign.pop(name)]))
            continue
        else:
            result.append((name, lines))
    if general_changes and not general_seen:
        head = [f"[{GENERAL}]", *(f"{key}={encode_value(value)}" for key, value in general_changes.items())]
        result.insert(1 if result and result[0][0] is None else 0, (GENERAL, head))
    for name, value in section_changes.items():
        result.append((name, _section_lines(name, value) + foreign.pop(name, [])))
    out: list[str] = []
    for name, lines in result:
        body = list(lines)
        while body and not body[-1].strip():
            body.pop()
        if not body:
            continue
        if out:
            out.append("")
        out.extend(body)
    return newline.join(out) + newline if out else ""


class ConfigFile:
    """config.conf каталога данных; без пути (база в памяти) - только память."""

    def __init__(self, path: Path | None, *, fs: Callable[[], ContextManager[None]] | None = None) -> None:
        self.path = path
        self._lock = threading.RLock()
        self._memory = ""
        # Контекст файловых операций (права владельца каталога данных); без него - права потока.
        self._fs = fs or contextlib.nullcontext

    def _read_text(self) -> str:
        if self.path is None:
            return self._memory
        try:
            with self._fs():
                return self.path.read_bytes().decode("utf-8-sig")
        except FileNotFoundError:
            return ""
        except (OSError, UnicodeDecodeError) as exc:
            raise StorageError(f"Файл настроек {self.path} не читается: {exc}") from exc

    def read(self) -> dict[str, Any]:
        with self._lock:
            return parse(self._read_text())

    def signature(self) -> tuple[int, int] | None:
        """(время изменения, размер) файла: правка снаружи меняет её."""
        if self.path is None:
            return None
        try:
            with self._fs():
                info = self.path.stat()
        except OSError:
            return None
        return info.st_mtime_ns, info.st_size

    def write(self, changes: dict[str, Any], deleted: list[str] | tuple[str, ...] = ()) -> None:
        with self._lock:
            text = apply_changes(self._read_text(), changes, deleted)
            if self.path is None:
                self._memory = text
                return
            from core.storage.files import atomic_write_text

            try:
                with self._fs():
                    atomic_write_text(self.path, text, new_mode=0o600)
            except OSError as exc:
                raise StorageError(f"Файл настроек {self.path} не записывается: {exc}") from exc
