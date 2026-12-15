"""Записи агентов хостов в базе.

`agents` - агент на хосте: идентификатор (его выдаёт ядро при регистрации), хэш токена
(core.secrets.hash_token), привязка к хосту (`host_iid`, один хост - один агент, удаление
хоста очищает ссылку: агент снова ждёт одобрения), состояние (`pending` - ждёт одобрения,
`approved`, `rejected`), признаки машины (`machine_id`, `product_uuid`) для распознавания
копий и повторной установки, имя машины и версия агента, `update_host` - отметка хоста «агент
обновляет адрес и MAC» (по умолчанию выключена, сбрасывается при новой привязке), `allow_jobs` - отметка «агент выполняет задачи» (так же выключена и сбрасывается; задания - `core/agents/jobs.py`). `agent_interfaces` - сетевые
интерфейсы агента (MAC и адреса) для подсказок привязки и правки записи хоста.

Время последней связи и адрес отправителя держит память ядра и пишет сюда пачками
(`touch_rows`), а не на каждый отчёт.
"""

from __future__ import annotations

import sqlite3
from typing import TYPE_CHECKING, Any

if TYPE_CHECKING:
    from core.storage.db import Database

STATES = ("pending", "approved", "rejected")

# Задания агентов: запуск (run) - одна задача на несколько агентов, job - выполнение на одном агенте.
# Шаги запуска - текст команд после подстановки параметров, общий для всех хостов запуска. Вывод - порции
# с номером (агент присылает по порядку, повтор отбрасывается). Запись остаётся и после удаления агента или
# хоста (имя хоста хранится в задании), старые запуски убирает очистка порциями.
JOB_TABLES_SQL = (
    """
    CREATE TABLE IF NOT EXISTS agent_runs (
        run_id TEXT PRIMARY KEY,
        task_iid TEXT NOT NULL DEFAULT '',
        task_name TEXT NOT NULL,
        timeout REAL NOT NULL,
        author TEXT NOT NULL DEFAULT '',
        created REAL NOT NULL
    )
    """,
    """
    CREATE TABLE IF NOT EXISTS agent_run_steps (
        run_id TEXT NOT NULL REFERENCES agent_runs(run_id) ON DELETE CASCADE,
        position INTEGER NOT NULL,
        text TEXT NOT NULL,
        PRIMARY KEY (run_id, position)
    )
    """,
    """
    CREATE TABLE IF NOT EXISTS agent_jobs (
        job_id TEXT PRIMARY KEY,
        run_id TEXT NOT NULL REFERENCES agent_runs(run_id) ON DELETE CASCADE,
        agent_id TEXT REFERENCES agents(agent_id) ON DELETE SET NULL,
        host_iid TEXT,
        host_name TEXT NOT NULL DEFAULT '',
        status TEXT NOT NULL CHECK (status IN ('queued', 'sent', 'running', 'done', 'failed', 'error',
                                               'cancelled', 'expired')),
        exit_code INTEGER,
        error TEXT NOT NULL DEFAULT '',
        expires REAL NOT NULL,
        created REAL NOT NULL,
        started REAL NOT NULL DEFAULT 0,
        finished REAL NOT NULL DEFAULT 0,
        updated REAL NOT NULL DEFAULT 0,
        last_seq INTEGER NOT NULL DEFAULT 0,
        output_size INTEGER NOT NULL DEFAULT 0,
        truncated INTEGER NOT NULL DEFAULT 0 CHECK (truncated IN (0, 1))
    )
    """,
    "CREATE INDEX IF NOT EXISTS agent_jobs_run ON agent_jobs(run_id)",
    "CREATE INDEX IF NOT EXISTS agent_jobs_agent ON agent_jobs(agent_id, status)",
    """
    CREATE TABLE IF NOT EXISTS agent_job_output (
        job_id TEXT NOT NULL REFERENCES agent_jobs(job_id) ON DELETE CASCADE,
        seq INTEGER NOT NULL,
        text TEXT NOT NULL,
        PRIMARY KEY (job_id, seq)
    )
    """,
)

TABLES_SQL = (
    """
    CREATE TABLE IF NOT EXISTS agents (
        agent_id TEXT PRIMARY KEY,
        host_iid TEXT UNIQUE REFERENCES hosts(iid) ON DELETE SET NULL,
        state TEXT NOT NULL CHECK (state IN ('pending', 'approved', 'rejected')),
        token_hash TEXT NOT NULL,
        origin TEXT NOT NULL DEFAULT '' CHECK (origin IN ('', 'wizard', 'manual', 'clone')),
        machine_id TEXT NOT NULL DEFAULT '',
        product_uuid TEXT NOT NULL DEFAULT '',
        hostname TEXT NOT NULL DEFAULT '',
        version TEXT NOT NULL DEFAULT '',
        script_hash TEXT NOT NULL DEFAULT '',
        route_mac TEXT NOT NULL DEFAULT '',
        address TEXT NOT NULL DEFAULT '',
        note TEXT NOT NULL DEFAULT '',
        update_host INTEGER NOT NULL DEFAULT 0 CHECK (update_host IN (0, 1)),
        allow_jobs INTEGER NOT NULL DEFAULT 0 CHECK (allow_jobs IN (0, 1)),
        last_seen REAL NOT NULL DEFAULT 0
    )
    """,
    """
    CREATE TABLE IF NOT EXISTS agent_interfaces (
        agent_id TEXT NOT NULL REFERENCES agents(agent_id) ON DELETE CASCADE,
        position INTEGER NOT NULL,
        name TEXT NOT NULL,
        mac TEXT NOT NULL DEFAULT '',
        address TEXT NOT NULL DEFAULT ''
    )
    """,
    "CREATE INDEX IF NOT EXISTS agent_interfaces_agent ON agent_interfaces(agent_id)",
)

FIELDS = ("agent_id", "host_iid", "state", "token_hash", "origin", "machine_id", "product_uuid", "hostname",
          "version", "script_hash", "route_mac", "address", "note", "update_host", "allow_jobs", "last_seen")
_NUMBERS = {"update_host": 0, "allow_jobs": 0, "last_seen": 0}
# Логические столбцы (в базе 0 и 1).
BOOLS = ("update_host", "allow_jobs")
# Описание машины из отчёта: меняется только при изменении.
DESCRIPTION = ("machine_id", "product_uuid", "hostname", "version", "script_hash", "route_mac")


# Столбцы, появившиеся после создания таблицы в уже существующих базах (шаг 1 правится на месте и
# повторяется при открытии базы, но CREATE TABLE IF NOT EXISTS столбцы не добавляет).
ADDED_COLUMNS = {"update_host": "INTEGER NOT NULL DEFAULT 0 CHECK (update_host IN (0, 1))",
                 "allow_jobs": "INTEGER NOT NULL DEFAULT 0 CHECK (allow_jobs IN (0, 1))"}


def create_tables(conn: sqlite3.Connection) -> None:
    for statement in TABLES_SQL:
        conn.execute(statement)
    for statement in JOB_TABLES_SQL:
        conn.execute(statement)
    present = {row[1] for row in conn.execute("PRAGMA table_info(agents)")}
    for name, definition in ADDED_COLUMNS.items():
        if name not in present:
            conn.execute(f"ALTER TABLE agents ADD COLUMN {name} {definition}")


def _rows(source: "Database | sqlite3.Connection", sql: str, params: Any = ()) -> list[tuple]:
    if isinstance(source, sqlite3.Connection):
        return source.execute(sql, params).fetchall()
    return source.query(sql, params)


def _interfaces(source: "Database | sqlite3.Connection", agent_id: str | None = None) -> dict[str, list[dict]]:
    sql = "SELECT agent_id, name, mac, address FROM agent_interfaces"
    params: tuple = ()
    if agent_id is not None:
        sql += " WHERE agent_id=?"
        params = (agent_id,)
    out: dict[str, list[dict]] = {}
    for owner, name, mac, address in _rows(source, sql + " ORDER BY agent_id, position", params):
        out.setdefault(owner, []).append({"name": name, "mac": mac, "address": address})
    return out


def _row(values: tuple, interfaces: dict[str, list[dict]]) -> dict[str, Any]:
    row = dict(zip(FIELDS, values))
    for name in BOOLS:
        row[name] = bool(row[name])
    row["interfaces"] = interfaces.get(row["agent_id"], [])
    return row


def read_rows(source: "Database | sqlite3.Connection") -> list[dict[str, Any]]:
    """Все агенты (зарегистрированный раньше - выше) с интерфейсами."""
    interfaces = _interfaces(source)
    return [_row(values, interfaces) for values in _rows(
        source, f"SELECT {', '.join(FIELDS)} FROM agents ORDER BY rowid")]


def read_row(source: "Database | sqlite3.Connection", agent_id: str) -> dict[str, Any] | None:
    found = _rows(source, f"SELECT {', '.join(FIELDS)} FROM agents WHERE agent_id=?", (agent_id,))
    return _row(found[0], _interfaces(source, agent_id)) if found else None


def find(source: "Database | sqlite3.Connection", where: str, params: tuple) -> list[dict[str, Any]]:
    ids = [agent_id for (agent_id,) in _rows(source, f"SELECT agent_id FROM agents WHERE {where}", params)]
    return [row for row in (read_row(source, agent_id) for agent_id in ids) if row is not None]


def insert_row(conn: sqlite3.Connection, row: dict[str, Any]) -> None:
    conn.execute(f"INSERT INTO agents({', '.join(FIELDS)}) VALUES({', '.join('?' * len(FIELDS))})",
                 tuple(int(row.get(name) or 0) if name in BOOLS else row.get(name, _NUMBERS.get(name, ""))
                       for name in FIELDS))
    write_interfaces(conn, row["agent_id"], row.get("interfaces") or [])


def update_row(conn: sqlite3.Connection, agent_id: str, values: dict[str, Any]) -> None:
    columns = [name for name in values if name in FIELDS and name != "agent_id"]
    if columns:
        conn.execute(f"UPDATE agents SET {', '.join(f'{name}=?' for name in columns)} WHERE agent_id=?",
                     (*[int(values[name]) if name in BOOLS else values[name] for name in columns], agent_id))
    if "interfaces" in values:
        write_interfaces(conn, agent_id, values["interfaces"])


def write_interfaces(conn: sqlite3.Connection, agent_id: str, interfaces: list[dict[str, Any]]) -> None:
    conn.execute("DELETE FROM agent_interfaces WHERE agent_id=?", (agent_id,))
    conn.executemany(
        "INSERT INTO agent_interfaces(agent_id, position, name, mac, address) VALUES(?, ?, ?, ?, ?)",
        [(agent_id, position, item["name"], item.get("mac") or "", item.get("address") or "")
         for position, item in enumerate(interfaces)])


def delete_row(conn: sqlite3.Connection, agent_id: str) -> bool:
    return conn.execute("DELETE FROM agents WHERE agent_id=?", (agent_id,)).rowcount > 0


def touch_rows(conn: sqlite3.Connection, items: list[tuple[str, float, str]]) -> None:
    """Время последней связи и адрес отправителя пачкой: (agent_id, last_seen, address)."""
    conn.executemany("UPDATE agents SET last_seen=?, address=? WHERE agent_id=?",
                     [(seen, address, agent_id) for agent_id, seen, address in items])


# --- Перенос между местами хранения ------------------------------------------------

def read_file_data(db: "Database") -> list[dict[str, Any]] | None:
    rows = read_rows(db)
    return rows or None


def write_file_data(conn: sqlite3.Connection, rows: list[Any] | None, report: list[str] | None = None) -> None:
    """Заменить агентов строками снимка (хосты уже записаны): ссылка на несуществующий хост
    очищается, строки с неверными полями отбрасываются."""
    conn.execute("DELETE FROM agents")
    known = {iid for (iid,) in conn.execute("SELECT iid FROM hosts")}
    skipped = 0
    for raw in rows if isinstance(rows, list) else []:
        if not isinstance(raw, dict) or not isinstance(raw.get("agent_id"), str) or raw.get("state") not in STATES \
                or not isinstance(raw.get("token_hash"), str):
            skipped += 1
            continue
        row = {name: raw.get(name) for name in FIELDS}
        for name in FIELDS:
            if name == "last_seen":
                row[name] = raw.get(name) if isinstance(raw.get(name), (int, float)) else 0
            elif name in BOOLS:
                row[name] = raw.get(name) is True
            elif name != "host_iid" and not isinstance(row[name], str):
                row[name] = ""
        if row["origin"] not in ("", "wizard", "manual", "clone"):
            row["origin"] = ""
        if row["host_iid"] not in known:
            row["host_iid"] = None
            if row["state"] == "approved":
                row["state"] = "pending"
        interfaces = [item for item in raw.get("interfaces") or [] if isinstance(item, dict)
                      and isinstance(item.get("name"), str)]
        insert_row(conn, {**row, "interfaces": interfaces})
    if skipped and report is not None:
        report.append(f"Агенты хостов: отброшено повреждённых записей {skipped}")
