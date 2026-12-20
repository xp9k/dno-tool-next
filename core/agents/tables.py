"""Записи агентов хостов в базе.

`agents` - агент на хосте: идентификатор (его выдаёт ядро при регистрации), хэш токена
(core.secrets.hash_token), привязка к хосту (`host_iid`, один хост - один агент, удаление
хоста очищает ссылку: агент снова ждёт одобрения), состояние (`pending` - ждёт одобрения,
`approved`, `rejected`), признаки машины (`machine_id`, `product_uuid`) для распознавания
копий и повторной установки, имя машины и версия агента, `update_host` - отметка хоста «агент
обновляет адрес и MAC» (выключена, сбрасывается при новой привязке; привязка тикетом мастера её включает), `allow_jobs` - отметка «агент выполняет задачи» (так же; задания - `core/agents/jobs.py`). `agent_interfaces` - сетевые
интерфейсы агента (MAC и адреса) для подсказок привязки и правки записи хоста.

Время последней связи и адрес отправителя держит память ядра и пишет сюда пачками
(`touch_rows`), а не на каждый отчёт.
"""

from __future__ import annotations

import sqlite3
from typing import TYPE_CHECKING, Any

from protocol.agents import AGENT_UPDATE_TASK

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
        update_version TEXT,
        update_hash TEXT,
        timeout REAL NOT NULL,
        author TEXT NOT NULL DEFAULT '',
        created REAL NOT NULL,
        schedule_id TEXT REFERENCES agent_schedules(schedule_id) ON DELETE SET NULL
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
        update_from TEXT,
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

# Расписание заданий (core/agents/schedules.py): задача (удаление задачи удаляет расписание), хосты (агент хоста
# берётся в момент запуска), значения параметров и правило. `once` - один раз в `run_at`, `interval` - каждые
# `every_min` минут, `weekly` - в `at_min` минут от полуночи (местное время компьютера ядра) в дни недели маски
# `weekdays` (понедельник - бит 0). `wait_min` - сколько задание ждёт агента и насколько может опоздать сам запуск.
# `last_due` - срок последнего разобранного запуска (выполненного или пропущенного), следующий срок
# вычисляется из него и правила. Итог последнего срабатывания: запуск `last_run_id` или ошибка `last_error`
# (запуск не создан), `last_skipped` - хосты, пропущенные последним запуском, с причинами.
SCHEDULE_TABLES_SQL = (
    """
    CREATE TABLE IF NOT EXISTS agent_schedules (
        schedule_id TEXT PRIMARY KEY,
        -- NULL означает встроенную задачу обновления, у неё нет строки в tasks.
        task_iid TEXT REFERENCES tasks(iid) ON DELETE CASCADE,
        enabled INTEGER NOT NULL DEFAULT 1 CHECK (enabled IN (0, 1)),
        kind TEXT NOT NULL CHECK (kind IN ('once', 'interval', 'weekly')),
        run_at REAL NOT NULL DEFAULT 0,
        every_min INTEGER NOT NULL DEFAULT 0,
        at_min INTEGER NOT NULL DEFAULT 0 CHECK (at_min BETWEEN 0 AND 1439),
        weekdays INTEGER NOT NULL DEFAULT 127 CHECK (weekdays BETWEEN 0 AND 127),
        wait_min INTEGER NOT NULL DEFAULT 0,
        last_due REAL NOT NULL DEFAULT 0,
        last_run_id TEXT REFERENCES agent_runs(run_id) ON DELETE SET NULL,
        last_error TEXT NOT NULL DEFAULT '',
        last_skipped TEXT NOT NULL DEFAULT '',
        created REAL NOT NULL
    )
    """,
    """
    CREATE TABLE IF NOT EXISTS agent_schedule_hosts (
        schedule_id TEXT NOT NULL REFERENCES agent_schedules(schedule_id) ON DELETE CASCADE,
        host_iid TEXT NOT NULL REFERENCES hosts(iid) ON DELETE CASCADE,
        position INTEGER NOT NULL,
        PRIMARY KEY (schedule_id, host_iid)
    )
    """,
    """
    CREATE TABLE IF NOT EXISTS agent_schedule_params (
        schedule_id TEXT NOT NULL REFERENCES agent_schedules(schedule_id) ON DELETE CASCADE,
        name TEXT NOT NULL,
        value TEXT NOT NULL,
        PRIMARY KEY (schedule_id, name)
    )
    """,
    "CREATE INDEX IF NOT EXISTS agent_runs_schedule ON agent_runs(schedule_id)",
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
# повторяется при открытии базы, но CREATE TABLE IF NOT EXISTS столбцы не добавляет): таблица - столбцы.
ADDED_COLUMNS = {
    "agents": {"update_host": "INTEGER NOT NULL DEFAULT 0 CHECK (update_host IN (0, 1))",
               "allow_jobs": "INTEGER NOT NULL DEFAULT 0 CHECK (allow_jobs IN (0, 1))"},
    "agent_jobs": {"update_from": "TEXT"},
    "agent_runs": {"schedule_id": "TEXT REFERENCES agent_schedules(schedule_id) ON DELETE SET NULL",
                   "update_version": "TEXT", "update_hash": "TEXT"},
}


def create_tables(conn: sqlite3.Connection) -> None:
    for statement in TABLES_SQL:
        conn.execute(statement)
    for statement in JOB_TABLES_SQL:
        conn.execute(statement)
    for table, columns in ADDED_COLUMNS.items():
        present = {row[1] for row in conn.execute(f"PRAGMA table_info({table})")}
        for name, definition in columns.items():
            if name not in present:
                conn.execute(f"ALTER TABLE {table} ADD COLUMN {name} {definition}")
    _rebuild_old_schedules(conn)
    for statement in SCHEDULE_TABLES_SQL:
        conn.execute(statement)


def _rebuild_old_schedules(conn: sqlite3.Connection) -> None:
    """Таблица расписаний прежней раскладки (без `run_at`, вид только interval|weekly) создаётся заново со своими
    строками: проверку CHECK и столбец без пересоздания таблицы не поменять."""
    row = conn.execute("SELECT sql FROM sqlite_master WHERE type='table' AND name='agent_schedules'").fetchone()
    if row is None:
        return
    # Встроенное обновление не ссылается на tasks. Сохраняем обычные расписания и связи запусков.
    if "'once'" in row[0] and not any(
        c[1] == "task_iid" and c[3] for c in conn.execute("PRAGMA table_info(agent_schedules)")
    ):
        return
    old = [name for (_cid, name, *_rest) in conn.execute("PRAGMA table_info(agent_schedules)")]
    schedules = conn.execute(f"SELECT {', '.join(old)} FROM agent_schedules").fetchall()
    hosts = conn.execute("SELECT schedule_id, host_iid, position FROM agent_schedule_hosts").fetchall()
    params = conn.execute("SELECT schedule_id, name, value FROM agent_schedule_params").fetchall()
    links = conn.execute("SELECT run_id, schedule_id FROM agent_runs WHERE schedule_id IS NOT NULL").fetchall()
    for table in ("agent_schedule_params", "agent_schedule_hosts", "agent_schedules"):
        conn.execute(f"DROP TABLE {table}")
    for statement in SCHEDULE_TABLES_SQL:
        conn.execute(statement)
    conn.executemany(f"INSERT INTO agent_schedules({', '.join(old)}) VALUES({', '.join('?' * len(old))})", schedules)
    conn.executemany("INSERT INTO agent_schedule_hosts(schedule_id, host_iid, position) VALUES(?, ?, ?)", hosts)
    conn.executemany("INSERT INTO agent_schedule_params(schedule_id, name, value) VALUES(?, ?, ?)", params)
    conn.executemany("UPDATE agent_runs SET schedule_id=? WHERE run_id=?", [(sid, rid) for rid, sid in links])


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

_SCHEDULE_FIELDS = ("schedule_id", "task_iid", "enabled", "kind", "run_at", "every_min", "at_min", "weekdays",
                    "wait_min", "last_due", "created")


def read_schedules(db: "Database") -> list[dict[str, Any]] | None:
    """Расписания заданий с хостами и параметрами (без итогов: история запусков не переносится)."""
    rows = [dict(zip(_SCHEDULE_FIELDS, values)) for values in db.query(
        f"SELECT {', '.join(_SCHEDULE_FIELDS)} FROM agent_schedules ORDER BY created, rowid")]
    for row in rows:
        if row["task_iid"] is None:
            row["task_iid"] = AGENT_UPDATE_TASK
    found = {row["schedule_id"]: row for row in rows}
    for row in rows:
        row["host_iids"], row["params"] = [], {}
    for schedule_id, host in db.query("SELECT schedule_id, host_iid FROM agent_schedule_hosts "
                                      "ORDER BY schedule_id, position"):
        if schedule_id in found:
            found[schedule_id]["host_iids"].append(host)
    for schedule_id, name, value in db.query("SELECT schedule_id, name, value FROM agent_schedule_params"):
        if schedule_id in found:
            found[schedule_id]["params"][name] = value
    return rows or None


def write_schedules(conn: sqlite3.Connection, rows: list[Any] | None, report: list[str] | None = None) -> None:
    """Заменить расписания строками снимка (хосты и задачи уже записаны): расписание задачи, которой нет,
    отбрасывается, хосты, которых нет, - тоже."""
    conn.execute("DELETE FROM agent_schedules")
    tasks = {iid for (iid,) in conn.execute("SELECT iid FROM tasks")}
    hosts = {iid for (iid,) in conn.execute("SELECT iid FROM hosts")}
    skipped = 0
    for raw in rows if isinstance(rows, list) else []:
        try:
            row = {name: raw[name] for name in _SCHEDULE_FIELDS}
            if row["task_iid"] == AGENT_UPDATE_TASK:
                row["task_iid"] = None
            elif row["task_iid"] not in tasks:
                raise ValueError(row["task_iid"])
            conn.execute(f"INSERT INTO agent_schedules({', '.join(_SCHEDULE_FIELDS)}) "
                         f"VALUES({', '.join('?' * len(_SCHEDULE_FIELDS))})",
                         tuple(int(row[name]) if name == "enabled" else row[name] for name in _SCHEDULE_FIELDS))
            conn.executemany("INSERT INTO agent_schedule_hosts(schedule_id, host_iid, position) VALUES(?, ?, ?)",
                             [(row["schedule_id"], iid, position)
                              for position, iid in enumerate(raw.get("host_iids") or []) if iid in hosts])
            conn.executemany("INSERT INTO agent_schedule_params(schedule_id, name, value) VALUES(?, ?, ?)",
                             [(row["schedule_id"], str(name), str(value))
                              for name, value in (raw.get("params") or {}).items()])
        except (KeyError, TypeError, ValueError, AttributeError, sqlite3.Error):
            skipped += 1
    if skipped and report is not None:
        report.append(f"Расписание агентов: отброшено записей {skipped}")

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
