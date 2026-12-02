"""Камеры в таблице базы.

Камера - строка `cameras`: адрес (площадка), кабинет, имя, адрес RTSP (`rtsp_host`) и
ссылка на учётные данные камер (`credential_iid` -> credentials, ON DELETE SET NULL:
удаление учётных данных возвращает камеру к учётным данным по умолчанию). Порядок
адресов, кабинетов и камер - столбец position (порядок обхода дерева «адрес - кабинет -
камера»). Параметры камер (плеер, запись, просмотр) - раздел `camera` файла config.conf.

Формат файла cameras.json (архив, перенос): список камер по порядку
{iid, address, cabinet, name, rtsp_host, credential_iid?}; ссылки нет - ключа нет.
"""

from __future__ import annotations

import sqlite3
import uuid
from typing import TYPE_CHECKING, Any

if TYPE_CHECKING:
    from core.storage.db import Database

TABLES_SQL = (
    """
    CREATE TABLE IF NOT EXISTS cameras (
        iid TEXT PRIMARY KEY,
        position INTEGER NOT NULL,
        address TEXT NOT NULL,
        cabinet TEXT NOT NULL,
        name TEXT NOT NULL,
        rtsp_host TEXT NOT NULL,
        credential_iid TEXT REFERENCES credentials(iid) ON DELETE SET NULL,
        UNIQUE (address, cabinet, name)
    )
    """,
    "CREATE INDEX IF NOT EXISTS cameras_credential ON cameras(credential_iid)",
)

TEXT_FIELDS = ("iid", "address", "cabinet", "name", "rtsp_host")


def create_tables(conn: sqlite3.Connection) -> None:
    for statement in TABLES_SQL:
        conn.execute(statement)


def _rows(source: "Database | sqlite3.Connection", sql: str, params: Any = ()) -> list[tuple]:
    if isinstance(source, sqlite3.Connection):
        return source.execute(sql, params).fetchall()
    return source.query(sql, params)


def read_rows(source: "Database | sqlite3.Connection") -> list[dict[str, str]]:
    """Камеры по порядку; credential_iid без ссылки - пустая строка."""
    return [{"iid": iid, "address": address, "cabinet": cabinet, "name": name, "rtsp_host": rtsp_host,
             "credential_iid": credential_iid or ""}
            for iid, address, cabinet, name, rtsp_host, credential_iid in _rows(
                source, "SELECT iid, address, cabinet, name, rtsp_host, credential_iid FROM cameras "
                        "ORDER BY position, rowid")]


def known_credentials(source: "Database | sqlite3.Connection") -> set[str]:
    """iid учётных данных камер."""
    return {row[0] for row in _rows(source, "SELECT iid FROM credentials WHERE scope='cameras'")}


def write_rows(conn: sqlite3.Connection, rows: list[dict[str, str]]) -> None:
    """Заменить камеры (ссылки уже проверены) внутри открытой транзакции."""
    conn.execute("DELETE FROM cameras")
    conn.executemany(
        "INSERT INTO cameras(iid, position, address, cabinet, name, rtsp_host, credential_iid) "
        "VALUES(?, ?, ?, ?, ?, ?, ?)",
        [(row["iid"], position, row["address"], row["cabinet"], row["name"], row["rtsp_host"],
          row.get("credential_iid") or None) for position, row in enumerate(rows)],
    )


def rows_to_tree(rows: list[dict[str, str]]) -> tuple[dict, dict, dict]:
    """(дерево {адрес: {кабинет: {камера: адрес RTSP}}}, {ключ «адрес::кабинет::камера»: iid},
    {iid камеры: iid учётных данных})."""
    tree: dict[str, dict[str, dict[str, str]]] = {}
    ids: dict[str, str] = {}
    links: dict[str, str] = {}
    for row in rows:
        tree.setdefault(row["address"], {}).setdefault(row["cabinet"], {})[row["name"]] = row["rtsp_host"]
        ids[f"{row['address']}::{row['cabinet']}::{row['name']}"] = row["iid"]
        if row.get("credential_iid"):
            links[row["iid"]] = row["credential_iid"]
    return tree, ids, links


def tree_to_rows(tree: dict, ids: dict, links: dict) -> list[dict[str, str]]:
    """Строки таблицы из проверенного дерева (обратное rows_to_tree)."""
    rows = []
    for address, cabinets in tree.items():
        for cabinet, cams in cabinets.items():
            for name, rtsp_host in cams.items():
                iid = ids[f"{address}::{cabinet}::{name}"]
                rows.append({"iid": iid, "address": address, "cabinet": cabinet, "name": name,
                             "rtsp_host": rtsp_host, "credential_iid": links.get(iid, "")})
    return rows


def clean_rows(raw: Any, known: set[str], report: list[str] | None = None) -> list[dict[str, str]]:
    """Камеры из файла: посторонние элементы и повторы (адрес, кабинет, имя) отбрасываются,
    пустой или повторный iid заменяется новым, ссылка на отсутствующие учётные данные
    снимается (число таких - в report)."""
    rows: list[dict[str, str]] = []
    seen_iids: set[str] = set()
    seen_keys: set[tuple[str, str, str]] = set()
    dropped = skipped = 0
    for item in raw if isinstance(raw, list) else []:
        if not isinstance(item, dict) or not all(isinstance(item.get(key, ""), str) for key in TEXT_FIELDS):
            skipped += 1
            continue
        row = {key: item.get(key) or "" for key in TEXT_FIELDS}
        key = (row["address"], row["cabinet"], row["name"])
        if key in seen_keys:
            skipped += 1
            continue
        seen_keys.add(key)
        if not row["iid"] or row["iid"] in seen_iids:
            row["iid"] = uuid.uuid4().hex
        seen_iids.add(row["iid"])
        credential = item.get("credential_iid")
        credential = credential if isinstance(credential, str) else ""
        if credential and credential not in known:
            dropped += 1
            credential = ""
        row["credential_iid"] = credential
        rows.append(row)
    if report is not None:
        if skipped:
            report.append(f"Камеры: пропущено неверных или повторяющихся записей {skipped}")
        if dropped:
            report.append(f"Камеры: ссылки на отсутствующие учётные данные сняты ({dropped})")
    return rows


def to_file(rows: list[dict[str, str]]) -> list[dict[str, str]]:
    """Строки в формате cameras.json: без пустой ссылки."""
    return [{key: value for key, value in row.items() if key != "credential_iid" or value} for row in rows]


def write_file_data(db: "Database", raw: Any, report: list[str] | None = None) -> int:
    """Заменить камеры содержимым файла (None - камер нет); вернуть число камер."""
    with db.transaction() as conn:
        rows = clean_rows(raw, known_credentials(conn), report)
        write_rows(conn, rows)
    return len(rows)


def read_file_data(source: "Database | sqlite3.Connection") -> list[dict[str, str]] | None:
    """Камеры в формате файла; камер нет - None."""
    return to_file(read_rows(source)) or None
