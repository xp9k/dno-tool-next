"""Списки окон в таблицах базы: хосты пингера, порты сканера, подписи узлов карты сети.

- `pinger_hosts`: адрес (ключ), порядок, отмечен ли (`checked`), цвет кривой `#RRGGBB`
  (`color`, NULL - цвета нет);
- `scanner_ports`: порт (ключ), порядок, включён ли (`enabled`); пустая таблица - порты по
  умолчанию (core/scanner/ports.py);
- `topology_names`: адрес узла (ключ) и подпись.

Параметры этих окон - раздел `network` файла config.conf.

Формат файла lists.json (архив, перенос): {"pinger_hosts": [{host, checked, color}],
"scanner_ports": [{port, enabled}], "topology_names": [{address, name}]}; color без цвета - "".
Списка нет в файле - таблица не меняется.
"""

from __future__ import annotations

import re
import sqlite3
from typing import TYPE_CHECKING, Any

if TYPE_CHECKING:
    from core.storage.db import Database

TABLES_SQL = (
    """
    CREATE TABLE IF NOT EXISTS pinger_hosts (
        host TEXT PRIMARY KEY,
        position INTEGER NOT NULL,
        checked INTEGER NOT NULL DEFAULT 0 CHECK (checked IN (0, 1)),
        color TEXT CHECK (color IS NULL OR length(color) = 7)
    )
    """,
    """
    CREATE TABLE IF NOT EXISTS scanner_ports (
        port INTEGER PRIMARY KEY CHECK (port BETWEEN 1 AND 65535),
        position INTEGER NOT NULL,
        enabled INTEGER NOT NULL CHECK (enabled IN (0, 1))
    )
    """,
    """
    CREATE TABLE IF NOT EXISTS topology_names (
        address TEXT PRIMARY KEY,
        name TEXT NOT NULL
    )
    """,
)

LISTS = ("pinger_hosts", "scanner_ports", "topology_names")
# Ключ записи каждого списка (слияние при переносе).
KEYS = {"pinger_hosts": "host", "scanner_ports": "port", "topology_names": "address"}
_COLOR = re.compile(r"#[0-9A-Fa-f]{6}")


def create_tables(conn: sqlite3.Connection) -> None:
    for statement in TABLES_SQL:
        conn.execute(statement)


def _rows(source: "Database | sqlite3.Connection", sql: str, params: Any = ()) -> list[tuple]:
    if isinstance(source, sqlite3.Connection):
        return source.execute(sql, params).fetchall()
    return source.query(sql, params)


def valid_color(value: Any) -> str:
    """Цвет `#RRGGBB` или пустая строка."""
    text = value.strip() if isinstance(value, str) else ""
    return text if _COLOR.fullmatch(text) else ""


# --- Чтение и запись -----------------------------------------------------------------

def read_list(source: "Database | sqlite3.Connection", name: str) -> list[dict[str, Any]]:
    """Записи списка по порядку в формате lists.json."""
    if name == "pinger_hosts":
        return [{"host": host, "checked": bool(checked), "color": color or ""}
                for host, checked, color in _rows(
                    source, "SELECT host, checked, color FROM pinger_hosts ORDER BY position, rowid")]
    if name == "scanner_ports":
        return [{"port": port, "enabled": bool(enabled)}
                for port, enabled in _rows(source, "SELECT port, enabled FROM scanner_ports ORDER BY position, rowid")]
    if name == "topology_names":
        return [{"address": address, "name": label}
                for address, label in _rows(source, "SELECT address, name FROM topology_names ORDER BY rowid")]
    raise KeyError(name)


def write_list(conn: sqlite3.Connection, name: str, rows: list[dict[str, Any]]) -> None:
    """Заменить записи списка (уже проверенные) внутри открытой транзакции."""
    if name == "pinger_hosts":
        conn.execute("DELETE FROM pinger_hosts")
        conn.executemany(
            "INSERT INTO pinger_hosts(host, position, checked, color) VALUES(?, ?, ?, ?)",
            [(row["host"], position, 1 if row["checked"] else 0, row["color"] or None)
             for position, row in enumerate(rows)])
    elif name == "scanner_ports":
        conn.execute("DELETE FROM scanner_ports")
        conn.executemany(
            "INSERT INTO scanner_ports(port, position, enabled) VALUES(?, ?, ?)",
            [(row["port"], position, 1 if row["enabled"] else 0) for position, row in enumerate(rows)])
    elif name == "topology_names":
        conn.execute("DELETE FROM topology_names")
        conn.executemany("INSERT INTO topology_names(address, name) VALUES(?, ?)",
                         [(row["address"], row["name"]) for row in rows])
    else:
        raise KeyError(name)


# --- Проверка ------------------------------------------------------------------------

def clean_list(name: str, raw: Any) -> tuple[list[dict[str, Any]], int]:
    """(записи без неверных и повторов, число отброшенных)."""
    rows: list[dict[str, Any]] = []
    seen: set[Any] = set()
    skipped = 0
    for item in raw if isinstance(raw, list) else []:
        row: dict[str, Any] | None = None
        if isinstance(item, dict):
            if name == "pinger_hosts":
                host = item.get("host")
                host = host.strip() if isinstance(host, str) else ""
                if host:
                    row = {"host": host, "checked": item.get("checked") is True, "color": valid_color(item.get("color"))}
            elif name == "scanner_ports":
                port, enabled = item.get("port"), item.get("enabled")
                if type(port) is int and 1 <= port <= 65535 and isinstance(enabled, bool):
                    row = {"port": port, "enabled": enabled}
            elif name == "topology_names":
                address, label = item.get("address"), item.get("name")
                if isinstance(address, str) and address and isinstance(label, str):
                    row = {"address": address, "name": label}
        key = row[KEYS[name]] if row is not None else None
        if row is None or key in seen:
            skipped += 1
            continue
        seen.add(key)
        rows.append(row)
    return rows, skipped


def clean_lists(raw: Any, report: list[str] | None = None) -> dict[str, list[dict[str, Any]]]:
    """Списки из lists.json (только те, что есть в файле), неверные записи - в report."""
    out: dict[str, list[dict[str, Any]]] = {}
    if not isinstance(raw, dict):
        return out
    for name in LISTS:
        if name not in raw:
            continue
        out[name], skipped = clean_list(name, raw[name])
        if skipped and report is not None:
            report.append(f"Списки ({name}): пропущено неверных или повторяющихся записей {skipped}")
    return out


# --- Файл ----------------------------------------------------------------------------

def read_file_data(source: "Database | sqlite3.Connection") -> dict[str, list[dict[str, Any]]]:
    """Все списки в формате lists.json (пустые - пустыми списками)."""
    return {name: read_list(source, name) for name in LISTS}


def write_file_data(conn: sqlite3.Connection, raw: Any, report: list[str] | None = None) -> None:
    """Заменить списки, которые есть в raw, внутри открытой транзакции."""
    for name, rows in clean_lists(raw, report).items():
        write_list(conn, name, rows)
