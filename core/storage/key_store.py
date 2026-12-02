"""Ключи SSH ядра системных данных в таблице базы.

Ключ - строка `ssh_keys`: имя (ключ записи, начинается с id_ed25519, id_rsa или id_ecdsa),
порядок, тип (`ssh-ed25519`, ...), закрытый ключ в формате OpenSSH/PEM (`private_key`,
защищён core.secrets с назначением CORE_SSH_KEY), строка открытого ключа, комментарий,
отметка ключа по умолчанию (`is_default`, частичный уникальный индекс: не больше одного) и
время добавления. Без отметки ключ по умолчанию - первый из id_ed25519, id_rsa, id_ecdsa.

Формат файла ssh_keys.json (архив, только с паролем экспорта; копирование хранилища):
список {name, type, private_key, public_key, comment, is_default, created_at} по порядку,
private_key - как хранится (под ключом хранилища или ключом пароля экспорта).
"""

from __future__ import annotations

import os
import sqlite3
import time
from typing import TYPE_CHECKING, Any

from core import secrets
from core.storage.secret_fields import CORE_SSH_KEY

if TYPE_CHECKING:
    from core.storage.db import Database

TABLES_SQL = (
    """
    CREATE TABLE IF NOT EXISTS ssh_keys (
        name TEXT PRIMARY KEY,
        position INTEGER NOT NULL,
        type TEXT NOT NULL,
        private_key TEXT NOT NULL,
        public_key TEXT NOT NULL,
        comment TEXT NOT NULL DEFAULT '',
        is_default INTEGER NOT NULL DEFAULT 0 CHECK (is_default IN (0, 1)),
        created_at REAL NOT NULL
    )
    """,
    "CREATE UNIQUE INDEX IF NOT EXISTS ssh_keys_one_default ON ssh_keys(is_default) WHERE is_default = 1",
)

FIELDS = ("name", "type", "private_key", "public_key", "comment", "is_default", "created_at")
# Порядок выбора ключа по умолчанию без отметки.
FALLBACK_ORDER = ("id_ed25519", "id_rsa", "id_ecdsa")
_PREFIXES = FALLBACK_ORDER


def create_tables(conn: sqlite3.Connection) -> None:
    for statement in TABLES_SQL:
        conn.execute(statement)


def valid_name(name: Any) -> bool:
    """Имя файла без каталогов, начинается с известного типа ключа."""
    if not isinstance(name, str) or not name or os.path.basename(name) != name or "/" in name or "\\" in name:
        return False
    return any(name == prefix or name.startswith(prefix + ".") for prefix in _PREFIXES)


def _rows(source: "Database | sqlite3.Connection", sql: str, params: Any = ()) -> list[tuple]:
    if isinstance(source, sqlite3.Connection):
        return source.execute(sql, params).fetchall()
    return source.query(sql, params)


def read_rows(source: "Database | sqlite3.Connection") -> list[dict[str, Any]]:
    """Ключи по порядку (закрытый ключ - как хранится)."""
    return [{"name": name, "type": key_type, "private_key": private_key, "public_key": public_key,
             "comment": comment, "is_default": bool(is_default), "created_at": created_at}
            for name, key_type, private_key, public_key, comment, is_default, created_at in _rows(
                source, "SELECT name, type, private_key, public_key, comment, is_default, created_at "
                        "FROM ssh_keys ORDER BY position, rowid")]


def write_rows(conn: sqlite3.Connection, rows: list[dict[str, Any]]) -> None:
    """Заменить ключи (уже проверенные) внутри открытой транзакции."""
    conn.execute("DELETE FROM ssh_keys")
    conn.executemany(
        "INSERT INTO ssh_keys(name, position, type, private_key, public_key, comment, is_default, created_at) "
        "VALUES(?, ?, ?, ?, ?, ?, ?, ?)",
        [(row["name"], position, row["type"], row["private_key"], row["public_key"], row["comment"],
          1 if row["is_default"] else 0, row["created_at"]) for position, row in enumerate(rows)],
    )


def clean_rows(raw: Any, report: list[str] | None = None) -> list[dict[str, Any]]:
    """Ключи из файла: без имени, без закрытого ключа и повторы отбрасываются, отметка
    по умолчанию остаётся только у первого отмеченного."""
    rows: list[dict[str, Any]] = []
    seen: set[str] = set()
    skipped = 0
    has_default = False
    for item in raw if isinstance(raw, list) else []:
        if (not isinstance(item, dict) or not valid_name(item.get("name")) or item["name"] in seen
                or not isinstance(item.get("private_key"), str) or not item["private_key"]):
            skipped += 1
            continue
        seen.add(item["name"])
        created = item.get("created_at")
        is_default = item.get("is_default") is True and not has_default
        has_default = has_default or is_default
        rows.append({"name": item["name"],
                     "type": item.get("type") if isinstance(item.get("type"), str) else "",
                     "private_key": item["private_key"],
                     "public_key": item.get("public_key") if isinstance(item.get("public_key"), str) else "",
                     "comment": item.get("comment") if isinstance(item.get("comment"), str) else "",
                     "is_default": is_default,
                     "created_at": float(created) if type(created) in (int, float) else time.time()})
    if skipped and report is not None:
        report.append(f"Ключи SSH ядра: пропущено неверных или нераскрываемых записей {skipped}")
    return rows


def read_file_data(source: "Database | sqlite3.Connection") -> list[dict[str, Any]]:
    """Ключи в формате ssh_keys.json (ключей нет - пустой список)."""
    return read_rows(source)


class CoreKeyStore:
    """Хранилище ключей ядра над таблицей `ssh_keys`."""

    def __init__(self, db: "Database") -> None:
        self._db = db

    @property
    def database(self) -> "Database":
        return self._db

    def rows(self) -> list[dict[str, Any]]:
        return read_rows(self._db)

    def get(self, name: str) -> dict[str, Any] | None:
        return next((row for row in self.rows() if row["name"] == name), None)

    def private_text(self, name: str) -> str:
        """Открытый текст закрытого ключа (нет или не раскрывается - пусто)."""
        rows = self._db.query("SELECT private_key FROM ssh_keys WHERE name=?", (name,))
        return secrets.reveal_or_empty(rows[0][0], CORE_SSH_KEY, self._db.box) if rows and rows[0][0] else ""

    def default_name(self) -> str:
        """Отмеченный ключ; без отметки - первый из id_ed25519, id_rsa, id_ecdsa; ключей нет - пусто."""
        rows = self._db.query("SELECT name, is_default FROM ssh_keys ORDER BY position, rowid")
        marked = next((name for name, is_default in rows if is_default), "")
        if marked:
            return marked
        names = {name for name, _ in rows}
        return next((name for name in FALLBACK_ORDER if name in names), "")

    def add(self, name: str, key_type: str, private_text: str, public_key: str, comment: str = "") -> None:
        """Добавить ключ в конец; первый ключ становится ключом по умолчанию."""
        with self._db.transaction() as conn:
            position = conn.execute("SELECT coalesce(max(position) + 1, 0) FROM ssh_keys").fetchone()[0]
            has_default = conn.execute("SELECT 1 FROM ssh_keys WHERE is_default=1").fetchone() is not None
            conn.execute(
                "INSERT INTO ssh_keys(name, position, type, private_key, public_key, comment, is_default, created_at) "
                "VALUES(?, ?, ?, ?, ?, ?, ?, ?)",
                (name, position, key_type, secrets.protect(private_text, CORE_SSH_KEY, self._db.box), public_key, comment,
                 0 if has_default else 1, time.time()))

    def delete(self, name: str) -> bool:
        with self._db.transaction() as conn:
            return conn.execute("DELETE FROM ssh_keys WHERE name=?", (name,)).rowcount > 0

    def set_default(self, name: str) -> bool:
        """Отметить ключ по умолчанию; ключа нет - False без изменений."""
        with self._db.transaction() as conn:
            if conn.execute("SELECT 1 FROM ssh_keys WHERE name=?", (name,)).fetchone() is None:
                return False
            conn.execute("UPDATE ssh_keys SET is_default=0 WHERE is_default=1 AND name!=?", (name,))
            conn.execute("UPDATE ssh_keys SET is_default=1 WHERE name=?", (name,))
        return True
