"""Записи нод в таблице базы.

Нода, к которой подключается эта копия, - строка `nodes`: подпись секции в дереве, адрес,
порт, открытый ключ TLS ноды (`pubkey`), секрет ключа доступа (`secret`, защищён
core.secrets с назначением NODE_RECORD_SECRET; пусто - вход служебным мастер-ключом) и
`autoconnect` (видимость секции и опрос). Порядок записей - столбец position. Параметры
самой ноды (приём подключений, ключи сервера) - раздел `nodes` файла config.conf.

Формат файла nodes.json (архив, перенос): список записей по порядку
{iid, name, host, port, pubkey, secret, autoconnect}; secret - как хранится (под ключом
хранилища или ключом пароля экспорта).
"""

from __future__ import annotations

import sqlite3
import uuid
from typing import TYPE_CHECKING, Any

if TYPE_CHECKING:
    from core.storage.db import Database

DEFAULT_PORT = 8801

TABLES_SQL = (
    """
    CREATE TABLE IF NOT EXISTS nodes (
        iid TEXT PRIMARY KEY,
        position INTEGER NOT NULL,
        name TEXT NOT NULL DEFAULT '',
        host TEXT NOT NULL DEFAULT '',
        port INTEGER NOT NULL CHECK (port BETWEEN 1 AND 65535),
        pubkey TEXT NOT NULL DEFAULT '',
        secret TEXT NOT NULL DEFAULT '',
        autoconnect INTEGER NOT NULL DEFAULT 1 CHECK (autoconnect IN (0, 1))
    )
    """,
)

FIELDS = ("iid", "name", "host", "port", "pubkey", "secret", "autoconnect")
_TEXT_FIELDS = ("name", "host", "pubkey", "secret")


def create_tables(conn: sqlite3.Connection) -> None:
    for statement in TABLES_SQL:
        conn.execute(statement)


def _rows(source: "Database | sqlite3.Connection", sql: str, params: Any = ()) -> list[tuple]:
    if isinstance(source, sqlite3.Connection):
        return source.execute(sql, params).fetchall()
    return source.query(sql, params)


def read_rows(source: "Database | sqlite3.Connection") -> list[dict[str, Any]]:
    """Записи нод по порядку (секрет - как хранится)."""
    return [{"iid": iid, "name": name, "host": host, "port": port, "pubkey": pubkey, "secret": secret,
             "autoconnect": bool(autoconnect)}
            for iid, name, host, port, pubkey, secret, autoconnect in _rows(
                source, "SELECT iid, name, host, port, pubkey, secret, autoconnect FROM nodes ORDER BY position, rowid")]


def write_rows(conn: sqlite3.Connection, rows: list[dict[str, Any]]) -> None:
    """Заменить записи нод (уже проверенные) внутри открытой транзакции."""
    conn.execute("DELETE FROM nodes")
    conn.executemany(
        "INSERT INTO nodes(iid, position, name, host, port, pubkey, secret, autoconnect) VALUES(?, ?, ?, ?, ?, ?, ?, ?)",
        [(row["iid"], position, row["name"], row["host"], row["port"], row["pubkey"], row["secret"],
          1 if row["autoconnect"] else 0) for position, row in enumerate(rows)],
    )


def clean_rows(raw: Any, report: list[str] | None = None) -> list[dict[str, Any]]:
    """Записи из файла: не объекты отбрасываются, поля неверного типа - значения по умолчанию,
    пустой или повторный iid заменяется новым (число отброшенных - в report)."""
    rows: list[dict[str, Any]] = []
    seen: set[str] = set()
    skipped = 0
    for item in raw if isinstance(raw, list) else []:
        if not isinstance(item, dict):
            skipped += 1
            continue
        row: dict[str, Any] = {key: item.get(key) if isinstance(item.get(key), str) else "" for key in _TEXT_FIELDS}
        port = item.get("port")
        row["port"] = port if type(port) is int and 1 <= port <= 65535 else DEFAULT_PORT
        autoconnect = item.get("autoconnect")
        row["autoconnect"] = autoconnect if isinstance(autoconnect, bool) else True
        iid = item.get("iid")
        row["iid"] = iid if isinstance(iid, str) and iid and iid not in seen else uuid.uuid4().hex
        seen.add(row["iid"])
        rows.append({key: row[key] for key in FIELDS})
    if skipped and report is not None:
        report.append(f"Ноды: пропущено неверных записей {skipped}")
    return rows


def read_file_data(source: "Database | sqlite3.Connection") -> list[dict[str, Any]] | None:
    """Записи в формате nodes.json; записей нет - None."""
    return read_rows(source) or None
