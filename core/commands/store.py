"""Дерево категорий и задач ядра: таблицы задач базы (core/commands/task_tables.py).

Дерево хранится в памяти в форме API (список категорий и задач) и пишется в таблицы
одной транзакцией сравнением по iid. Запись через API строгая: поле, которого нет в схеме,
- Invalid. Импорт файла меняет задачи в памяти (неизвестные поля отбрасываются с
предупреждением), запись в базу - «Сохранить задачи» или редактор. Экспорт - текст формата
commands.json (`indent=4, sort_keys=True, ensure_ascii=False`).
"""

from __future__ import annotations

import copy
import json
import logging
import threading
import uuid
from collections.abc import Callable
from typing import Any

from core.commands.importing import find_conflicts, format_stats_message, merge_command_trees, preview_merge
from core.commands.schema import validate_command_tree
from core.commands.task_tables import TaskCleaner, read_tree, write_tree
from core.errors import Conflict, Invalid, StorageError
from core.storage.db import Database

log = logging.getLogger(__name__)

ChangeListener = Callable[[int], None]


def assign_task_iids(items: Any, seen: set[str] | None = None) -> None:
    """Выдать iid задачам без него и дублям (_assign_tasks_iids_recursive)."""
    if seen is None:
        seen = set()
    if not isinstance(items, list):
        return
    for item in items:
        if not isinstance(item, dict):
            continue
        if "name" in item and "commands" in item:
            iid = item.get("iid")
            if not iid:
                item["iid"] = uuid.uuid4().hex
            elif iid in seen:
                log.warning("commands.json: повтор iid %s (%s), выдан новый", iid, item.get("name"))
                item["iid"] = uuid.uuid4().hex
            seen.add(item["iid"])
        elif len(item) == 1:
            children = next(iter(item.values()))
            if isinstance(children, list):
                assign_task_iids(children, seen)


def find_task(items: Any, iid: str) -> dict[str, Any] | None:
    if not isinstance(items, list):
        return None
    for item in items:
        if not isinstance(item, dict):
            continue
        if "name" in item and "commands" in item:
            if item.get("iid") == iid:
                return item
        elif len(item) == 1:
            found = find_task(next(iter(item.values())), iid)
            if found is not None:
                return found
    return None


def count_tasks(items: Any) -> int:
    count = 0
    if not isinstance(items, list):
        return 0
    for item in items:
        if not isinstance(item, dict):
            continue
        if "name" in item and "commands" in item:
            count += 1
        elif len(item) == 1:
            count += count_tasks(next(iter(item.values())))
    return count


def dump_commands(data: Any) -> str:
    """Текст файла задач (формат commands.json)."""
    return json.dumps(data, ensure_ascii=False, indent=4, sort_keys=True)


def parse_commands_text(text: str) -> list[Any]:
    """Разобрать и проверить содержимое файла задач (_load_commands_from_file_internal)."""
    try:
        data = json.loads(text)
    except json.JSONDecodeError as error:
        raise ValueError(f"ошибка JSON в строке {error.lineno}: {error.msg}") from None
    validate_command_tree(data)
    return data


class CommandStore:
    def __init__(self, db: Database, on_change: ChangeListener | None = None,
                 on_toolbar_change: Callable[[], None] | None = None) -> None:
        self._db = db
        self._lock = threading.RLock()
        self._on_change = on_change
        # Удаление задачи убрало кнопки пользовательских панелей (каскад базы).
        self._on_toolbar_change = on_toolbar_change
        self._data: list[Any] = []
        self._revision = 0
        # Ошибка загрузки: пока она есть, задачи в базе не перезаписываются.
        self._load_error: str | None = None

    def load(self) -> None:
        with self._lock:
            self._load_locked()

    def reload(self) -> None:
        """Перечитать задачи из базы (после переноса данных) и сообщить подписчикам."""
        with self._lock:
            self._load_locked()
            revision = self._revision
        self._notify(revision)

    def _load_locked(self) -> None:
        self._revision += 1
        if self._db.error:
            self._data = []
            self._load_error = self._db.error
            return
        try:
            data = read_tree(self._db)
        except StorageError as error:
            self._load_error = f"задачи в базе: {error.message}"
            log.error("Задачи не загружены: %s", self._load_error)
            self._data = []
            return
        self._data = data
        self._load_error = None

    def snapshot(self) -> dict[str, Any]:
        with self._lock:
            return {
                "revision": self._revision,
                "tasks": copy.deepcopy(self._data),
                "error": self._load_error,
            }

    def find(self, iid: str) -> dict[str, Any] | None:
        with self._lock:
            task = find_task(self._data, iid)
            return copy.deepcopy(task) if task is not None else None

    @staticmethod
    def _strict(data: Any) -> list[Any]:
        """Проверенное дерево в форме схемы (API): ошибка формата или лишнее поле - Invalid."""
        try:
            validate_command_tree(data)
        except ValueError as error:
            raise Invalid(str(error)) from None
        data = TaskCleaner(strict=True).tree(data)
        assign_task_iids(data)
        return data

    @staticmethod
    def _from_file(data: Any) -> tuple[list[Any], list[str]]:
        """Дерево из файла: неизвестные поля отброшены; (дерево, предупреждения)."""
        cleaner = TaskCleaner(strict=False)
        data = cleaner.tree(data)
        assign_task_iids(data)
        return data, cleaner.warnings()

    def replace(self, data: Any, expected: int | None = None) -> int:
        """Заменить дерево целиком после проверки и записать в базу."""
        data = self._strict(data)
        with self._lock:
            if expected is not None and expected != self._revision:
                raise Conflict("Задачи изменены другим клиентом", self._revision)
            self._check_loaded()
            removed_buttons = self._write_locked(data)
            self._data = data
            self._revision += 1
            revision = self._revision
        self._notify(revision, removed_buttons)
        return revision

    def _check_loaded(self) -> None:
        if self._load_error:
            raise StorageError(
                f"Задачи не были загружены ({self._load_error}). "
                "Замените их импортом: сохранение поверх них отключено."
            )

    # --- Импорт и сохранение --------------------------------------------------------
    # Импорт меняет задачи только в памяти; базу пишет «Сохранить задачи» или редактор.

    def tasks_count(self) -> int:
        with self._lock:
            return count_tasks(self._data)

    def preview_import(self, imported: Any) -> dict[str, Any]:
        """Превью режима «Обновить»: статистика, число задач, конфликты."""
        if not isinstance(imported, list):
            raise Invalid("Файл должен содержать список команд")
        with self._lock:
            existing = copy.deepcopy(self._data)
        try:
            conflicts = find_conflicts(existing, imported)
        except Exception:  # noqa: BLE001 - при ошибке разбора конфликтов нет
            conflicts = []
        return {
            "stats": preview_merge(existing, imported),
            "local_count": count_tasks(existing),
            "conflicts": conflicts,
        }

    def import_replace(self, data: Any) -> dict[str, Any]:
        """Режим «Заменить все»: задачи из файла после полной проверки."""
        try:
            validate_command_tree(data)
        except ValueError as error:
            raise Invalid(str(error)) from None
        data, warnings = self._from_file(data)
        with self._lock:
            self._data = data
            self._load_error = None
            self._revision += 1
            revision = self._revision
            count = count_tasks(data)
        self._notify(revision)
        return {"message": _with_warnings(f"Импортировано команд: {count}", warnings),
                "stats": {"mode": "replace", "total_imported": count}, "warnings": warnings}

    def import_merge(self, imported: Any, resolution: dict[str, str] | None) -> dict[str, Any]:
        """Режим «Обновить»: слияние по iid, ничего не удаляет."""
        if not isinstance(imported, list):
            raise Invalid("Файл должен содержать список команд")
        imported, warnings = self._from_file(imported)
        with self._lock:
            merged = copy.deepcopy(self._data)
            stats = merge_command_trees(merged, imported, resolution=resolution)
            assign_task_iids(merged)
            self._data = merged
            self._revision += 1
            revision = self._revision
        stats = {**stats, "mode": "merge"}
        if resolution:
            stats["conflicts_resolved"] = "mine" if resolution.get("name") == "mine" else "theirs"
        self._notify(revision)
        return {"message": _with_warnings(format_stats_message(stats, "merge"), warnings), "stats": stats,
                "warnings": warnings}

    def save(self) -> str:
        """Записать задачи из памяти в базу."""
        with self._lock:
            self._check_loaded()
            removed_buttons = self._write_locked(self._data)
            message = f"Экспортировано команд: {count_tasks(self._data)}"
        if removed_buttons:
            self._notify_toolbar()
        return message

    def export_text(self) -> tuple[str, int]:
        """Текст файла задач для экспорта и число задач."""
        with self._lock:
            return dump_commands(self._data), count_tasks(self._data)

    def _write_locked(self, data: list[Any]) -> int:
        """Записать дерево; вернуть число кнопок панелей, удалённых вместе с задачами."""
        try:
            with self._db.transaction() as conn:
                before = conn.execute("SELECT count(*) FROM toolbar_buttons").fetchone()[0]
                write_tree(conn, data)
                after = conn.execute("SELECT count(*) FROM toolbar_buttons").fetchone()[0]
        except StorageError as error:
            raise StorageError(f"Не удалось сохранить задачи: {error.message}") from error
        return before - after

    def _notify(self, revision: int, removed_buttons: int = 0) -> None:
        if self._on_change is not None:
            try:
                self._on_change(revision)
            except Exception:  # noqa: BLE001
                log.exception("Ошибка обработчика изменения задач")
        if removed_buttons:
            self._notify_toolbar()

    def _notify_toolbar(self) -> None:
        if self._on_toolbar_change is not None:
            try:
                self._on_toolbar_change()
            except Exception:  # noqa: BLE001
                log.exception("Ошибка обработчика изменения панелей")


def _with_warnings(message: str, warnings: list[str]) -> str:
    return "\n".join([message, *warnings])
