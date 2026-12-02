"""Пользовательские панели кнопок в таблицах базы.

Панель - строка toolbar_panels, кнопка - toolbar_buttons. Кнопка запускает задачу
(task_iid -> tasks): удаление задачи удаляет её кнопки каскадом, удаление панели - кнопки
панели. Порядок - столбец position.

Формат API и файла toolbar.json: список панелей {iid, name, buttons: [{iid, name, task_iid,
icon}], icon_size (16..64), show_name}. Через API кнопка без задачи или с задачей, которой
нет в базе, - Invalid; при импорте файла такие кнопки отбрасываются с записью в отчёт.
"""

from __future__ import annotations

import logging
import sqlite3
import threading
import uuid
from collections.abc import Callable
from typing import TYPE_CHECKING, Any

from core.errors import Invalid

if TYPE_CHECKING:
    from core.storage.db import Database

log = logging.getLogger(__name__)

ICON_SIZES = (16, 64)
DEFAULT_ICON_SIZE = 32

TABLES_SQL = (
    """
    CREATE TABLE IF NOT EXISTS toolbar_panels (
        iid TEXT PRIMARY KEY,
        position INTEGER NOT NULL,
        name TEXT NOT NULL DEFAULT '',
        icon_size INTEGER NOT NULL DEFAULT 32 CHECK (icon_size BETWEEN 16 AND 64),
        show_name INTEGER NOT NULL DEFAULT 1 CHECK (show_name IN (0, 1))
    )
    """,
    """
    CREATE TABLE IF NOT EXISTS toolbar_buttons (
        iid TEXT PRIMARY KEY,
        panel_iid TEXT NOT NULL REFERENCES toolbar_panels(iid) ON DELETE CASCADE,
        position INTEGER NOT NULL,
        name TEXT NOT NULL DEFAULT '',
        task_iid TEXT NOT NULL REFERENCES tasks(iid) ON DELETE CASCADE,
        icon TEXT NOT NULL DEFAULT ''
    )
    """,
    "CREATE INDEX IF NOT EXISTS toolbar_buttons_panel ON toolbar_buttons(panel_iid, position)",
    "CREATE INDEX IF NOT EXISTS toolbar_buttons_task ON toolbar_buttons(task_iid)",
)


def create_tables(conn: sqlite3.Connection) -> None:
    for statement in TABLES_SQL:
        conn.execute(statement)


def _icon_size(value: Any) -> int:
    try:
        size = int(value)
    except (TypeError, ValueError):
        return DEFAULT_ICON_SIZE
    return max(ICON_SIZES[0], min(ICON_SIZES[1], size))


def _text(value: Any) -> str:
    return str(value or "")


def clean_panels(raw: Any) -> list[dict[str, Any]]:
    """Панели из запроса или файла: посторонние элементы отбрасываются, поля - строки,
    размер иконок - в 16..64; пустые и повторяющиеся iid заменяются новыми."""
    seen: set[str] = set()

    def iid(value: Any) -> str:
        text = _text(value)
        if not text or text in seen:
            text = uuid.uuid4().hex
        seen.add(text)
        return text

    panels: list[dict[str, Any]] = []
    for panel in raw if isinstance(raw, list) else []:
        if not isinstance(panel, dict):
            continue
        buttons = []
        for button in panel.get("buttons") or []:
            if not isinstance(button, dict):
                continue
            buttons.append({"iid": iid(button.get("iid")), "name": _text(button.get("name")),
                            "task_iid": _text(button.get("task_iid")), "icon": _text(button.get("icon"))})
        panels.append({"iid": iid(panel.get("iid")), "name": _text(panel.get("name")), "buttons": buttons,
                       "icon_size": _icon_size(panel.get("icon_size", DEFAULT_ICON_SIZE)),
                       "show_name": bool(panel.get("show_name", True))})
    return panels


def _rows(source: "Database | sqlite3.Connection", sql: str) -> list[tuple]:
    if isinstance(source, sqlite3.Connection):
        return source.execute(sql).fetchall()
    return source.query(sql)


def read_panels(source: "Database | sqlite3.Connection") -> list[dict[str, Any]]:
    """Панели из таблиц базы (или соединения с базой другой копии программы)."""
    buttons: dict[str, list[dict[str, Any]]] = {}
    for iid, panel_iid, name, task_iid, icon in _rows(
            source, "SELECT iid, panel_iid, name, task_iid, icon FROM toolbar_buttons ORDER BY panel_iid, position"):
        buttons.setdefault(panel_iid, []).append({"iid": iid, "name": name, "task_iid": task_iid, "icon": icon})
    return [{"iid": iid, "name": name, "buttons": buttons.get(iid, []), "icon_size": icon_size,
             "show_name": bool(show_name)}
            for iid, name, icon_size, show_name in _rows(
                source, "SELECT iid, name, icon_size, show_name FROM toolbar_panels ORDER BY position, rowid")]


def write_panels(conn: sqlite3.Connection, panels: list[dict[str, Any]]) -> None:
    """Заменить панели (форма clean_panels, задачи кнопок существуют) внутри открытой транзакции."""
    conn.execute("DELETE FROM toolbar_panels")
    for position, panel in enumerate(panels):
        conn.execute("INSERT INTO toolbar_panels(iid, position, name, icon_size, show_name) VALUES(?, ?, ?, ?, ?)",
                     (panel["iid"], position, panel["name"], panel["icon_size"], int(panel["show_name"])))
        conn.executemany(
            "INSERT INTO toolbar_buttons(iid, panel_iid, position, name, task_iid, icon) VALUES(?, ?, ?, ?, ?, ?)",
            [(button["iid"], panel["iid"], number, button["name"], button["task_iid"], button["icon"])
             for number, button in enumerate(panel["buttons"])])


def drop_orphan_buttons(panels: list[dict[str, Any]], known_tasks: set[str], report: list[str]) -> None:
    """Убрать кнопки без задачи или с задачей, которой нет (их число - в report)."""
    dropped = 0
    for panel in panels:
        kept = [button for button in panel["buttons"] if button["task_iid"] in known_tasks]
        dropped += len(panel["buttons"]) - len(kept)
        panel["buttons"] = kept
    if dropped:
        report.append(f"Панели: кнопки без задачи отброшены ({dropped})")


def write_file_data(db: "Database", raw: Any, report: list[str] | None = None) -> int:
    """Заменить панели содержимым файла (None - панелей нет); вернуть число панелей."""
    from core.commands.task_tables import task_iids

    panels = clean_panels(raw)
    with db.transaction() as conn:
        drop_orphan_buttons(panels, task_iids(conn), report if report is not None else [])
        write_panels(conn, panels)
    return len(panels)


def read_file_data(source: "Database | sqlite3.Connection") -> list[dict[str, Any]] | None:
    """Панели в формате файла; панелей нет - None."""
    return read_panels(source) or None


class ToolbarStore:
    """Панели для API: GET и PUT /custom-toolbar ({"panels": [...]})."""

    def __init__(self, db: "Database", on_change: Callable[[], None] | None = None) -> None:
        self._db = db
        self._on_change = on_change
        self._lock = threading.Lock()

    def panels(self) -> dict[str, Any]:
        """{"panels": [...]}; недоступная база - пустой список."""
        try:
            return {"panels": read_panels(self._db)}
        except Exception as exc:  # noqa: BLE001 - панели не должны ронять окно
            log.error("Панели не прочитаны: %s", exc)
            return {"panels": []}

    def replace(self, raw: Any) -> dict[str, Any]:
        """Заменить панели; у кнопки должна быть существующая задача."""
        from core.commands.task_tables import task_iids

        if not isinstance(raw, list):
            raise Invalid("panels: ожидается список")
        panels = clean_panels(raw)
        with self._lock:
            with self._db.transaction() as conn:
                known = task_iids(conn)
                for panel in panels:
                    for button in panel["buttons"]:
                        if not button["task_iid"]:
                            raise Invalid(f"Кнопка «{button['name'] or '?'}» без команды.")
                        if button["task_iid"] not in known:
                            raise Invalid(f"Кнопка «{button['name'] or '?'}»: задача не найдена "
                                          "(сохраните задачи и повторите).")
                write_panels(conn, panels)
        self.notify()
        return self.panels()

    def notify(self) -> None:
        if self._on_change is not None:
            try:
                self._on_change()
            except Exception:  # noqa: BLE001 - подписчик не отменяет сохранённое
                log.exception("Ошибка обработчика изменения панелей")
