"""Пользователи веб-сервера управления в таблице базы.

Пользователь - строка `web_users`: имя входа (ключ) и необратимый хэш пароля
(core.secrets.hash_password, `scrypt$...`; пусто - войти нельзя). Порядок - столбец
position: первый пользователь с паролем открывает страницы по одноразовой ссылке.
Остальные параметры веба и LDAP - раздел `web` файла config.conf.

Формат файла web_users.json (архив, перенос): список {username, password_hash} по порядку.
"""

from __future__ import annotations

import sqlite3
from typing import TYPE_CHECKING, Any

from core import secrets

if TYPE_CHECKING:
    from core.storage.db import Database

TABLES_SQL = (
    """
    CREATE TABLE IF NOT EXISTS web_users (
        username TEXT PRIMARY KEY,
        position INTEGER NOT NULL,
        password_hash TEXT NOT NULL DEFAULT ''
    )
    """,
)


def create_tables(conn: sqlite3.Connection) -> None:
    for statement in TABLES_SQL:
        conn.execute(statement)


def _rows(source: "Database | sqlite3.Connection", sql: str, params: Any = ()) -> list[tuple]:
    if isinstance(source, sqlite3.Connection):
        return source.execute(sql, params).fetchall()
    return source.query(sql, params)


def read_rows(source: "Database | sqlite3.Connection") -> list[dict[str, str]]:
    """Пользователи по порядку: {username, password_hash}."""
    return [{"username": username, "password_hash": password_hash}
            for username, password_hash in _rows(
                source, "SELECT username, password_hash FROM web_users ORDER BY position, rowid")]


def write_rows(conn: sqlite3.Connection, rows: list[dict[str, str]]) -> None:
    """Заменить пользователей (уже проверенных) внутри открытой транзакции."""
    conn.execute("DELETE FROM web_users")
    conn.executemany(
        "INSERT INTO web_users(username, position, password_hash) VALUES(?, ?, ?)",
        [(row["username"], position, row["password_hash"]) for position, row in enumerate(rows)],
    )


def clean_rows(raw: Any, report: list[str] | None = None) -> list[dict[str, str]]:
    """Пользователи из файла: без имени и повторы отбрасываются, не хэш вместо пароля - пусто."""
    rows: list[dict[str, str]] = []
    seen: set[str] = set()
    skipped = 0
    for item in raw if isinstance(raw, list) else []:
        username = item.get("username") if isinstance(item, dict) else None
        username = username.strip() if isinstance(username, str) else ""
        if not username or username in seen:
            skipped += 1
            continue
        seen.add(username)
        password_hash = item.get("password_hash")
        rows.append({"username": username,
                     "password_hash": password_hash if secrets.is_password_hash(password_hash) else ""})
    if skipped and report is not None:
        report.append(f"Пользователи веба: пропущено неверных или повторяющихся записей {skipped}")
    return rows


def read_file_data(source: "Database | sqlite3.Connection") -> list[dict[str, str]] | None:
    """Пользователи в формате web_users.json; пользователей нет - None."""
    return read_rows(source) or None
