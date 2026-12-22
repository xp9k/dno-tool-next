"""Задания DNO Recovery: записи ядра о заданиях хостов, их шагах и журнале.

Задание - очередь редактора разделов, которую нельзя выполнить на работающей системе: ядро кладёт её
на раздел EFI хоста (EFI/DNO/job.json) и перезагружает хост в DNO Recovery, Recovery выполняет её сам
(без связи с ядром) и возвращает хост в систему; при ошибке остаётся в Recovery и ждёт оператора.
Ход ядро видит по каналу Recovery (agent-status, job-log), итог и полный журнал читает с раздела EFI,
когда хост снова в системе.

Хранение - таблицы инструмента recovery (core/storage/tooldata.py): задание, шаги, строки журнала;
хост задания - ссылка на hosts (удаление хоста удаляет его задания). Событие partitions.job {job, lines?}
получают все программы: запись задания (без журнала) и новые строки журнала.
"""

from __future__ import annotations

import threading
import time
from typing import Any, Callable

from protocol.recovery import JOB_ACTIVE, JOB_FINAL

NAMESPACE = "recovery"
# Состояния: scheduled - задание собрано, хост ещё не перезагружен; rebooting - хост перезагружается
# в Recovery; running - Recovery выполняет задание; done, failed - итог Recovery; interrupted - Recovery
# начал задание, но итога нет (питание, сбой); expired - хост загрузил систему, не выполнив задание;
# cancelled - оператор перестал ждать задание.
ACTIVE = JOB_ACTIVE
FINAL = JOB_FINAL
STATES = ACTIVE + FINAL
LOG_LIMIT = 5000
KEEP_PER_HOST = 20
TEXT_LIMIT = 2000

MIGRATIONS = [
    """
    CREATE TABLE {t:jobs} (
        id TEXT NOT NULL,
        iid {host_ref},
        created REAL NOT NULL,
        author TEXT NOT NULL DEFAULT '',
        state TEXT NOT NULL,
        total INTEGER NOT NULL DEFAULT 0,
        step INTEGER NOT NULL DEFAULT -1,
        failed_step INTEGER NOT NULL DEFAULT -1,
        error TEXT NOT NULL DEFAULT '',
        finished REAL NOT NULL DEFAULT 0,
        acknowledged INTEGER NOT NULL DEFAULT 0,
        boot_before TEXT NOT NULL DEFAULT '',
        machine_id TEXT NOT NULL DEFAULT ''
    );
    CREATE UNIQUE INDEX {t:jobs_id} ON {t:jobs}(id);
    CREATE INDEX {t:jobs_iid} ON {t:jobs}(iid, created);
    CREATE TABLE {t:job_steps} (
        job_id TEXT NOT NULL REFERENCES {t:jobs}(id) ON DELETE CASCADE,
        idx INTEGER NOT NULL,
        text TEXT NOT NULL,
        state TEXT NOT NULL DEFAULT 'pending',
        error TEXT NOT NULL DEFAULT ''
    );
    CREATE UNIQUE INDEX {t:job_steps_key} ON {t:job_steps}(job_id, idx);
    CREATE TABLE {t:job_log} (
        job_id TEXT NOT NULL REFERENCES {t:jobs}(id) ON DELETE CASCADE,
        seq INTEGER NOT NULL,
        at REAL NOT NULL,
        text TEXT NOT NULL
    );
    CREATE UNIQUE INDEX {t:job_log_key} ON {t:job_log}(job_id, seq);
    """,
]

COLUMNS = ("id", "iid", "created", "author", "state", "total", "step", "failed_step", "error", "finished",
           "acknowledged", "boot_before", "machine_id")
STEP_STATES = ("pending", "running", "done", "failed")


def _clip(text: Any) -> str:
    return " ".join(str(text or "").split())[:TEXT_LIMIT]


def _clip_line(text: Any) -> str:
    """Строка журнала: отступ (список операций задания) сохраняется, управляющие символы - пробелы."""
    return "".join(ch if ch.isprintable() else " " for ch in str(text or "").rstrip())[:TEXT_LIMIT]


class RecoveryJobs:
    """Записи заданий в базе ядра; изменения публикуются событием partitions.job."""

    def __init__(self, hub: Any, publish: Callable[[str, dict], Any]) -> None:
        self.storage = hub.tool(NAMESPACE)
        self.storage.define_tables(MIGRATIONS)
        self._publish = publish
        self._lock = threading.RLock()
        self._unsubscribe = hub.subscribe(NAMESPACE, self._changed)

    def close(self) -> None:
        self._unsubscribe()

    def _changed(self, change: Any) -> None:
        if change.reloaded:
            self.storage.define_tables(MIGRATIONS)

    # --- чтение ---------------------------------------------------------------

    def _row(self, row: tuple) -> dict[str, Any]:
        item = dict(zip(COLUMNS, row))
        item["acknowledged"] = bool(item["acknowledged"])
        return item

    def get(self, job_id: str, steps: bool = True) -> dict[str, Any] | None:
        rows = self.storage.query("SELECT %s FROM {t:jobs} WHERE id=?" % ", ".join(COLUMNS), (job_id,))
        if not rows:
            return None
        item = self._row(rows[0])
        if steps:
            item["steps"] = [{"index": idx, "text": text, "state": state, "error": error}
                             for idx, text, state, error in self.storage.query(
                                 "SELECT idx, text, state, error FROM {t:job_steps} WHERE job_id=? ORDER BY idx",
                                 (job_id,))]
        return item

    def items(self, iid: str = "", active: bool = False) -> list[dict[str, Any]]:
        """Задания хоста (или всех хостов) от новых к старым; active - идущие и итоги без отметки
        «просмотрено» (их показывает отметка хоста)."""
        where, params = [], []
        if iid:
            where.append("iid=?")
            params.append(iid)
        if active:
            where.append("(state IN (%s) OR acknowledged=0)" % ", ".join("?" * len(ACTIVE)))
            params += list(ACTIVE)
        sql = "SELECT %s FROM {t:jobs}%s ORDER BY created DESC" % (
            ", ".join(COLUMNS), (" WHERE " + " AND ".join(where)) if where else "")
        return [dict(self.get(self._row(row)["id"]) or {}) for row in self.storage.query(sql, tuple(params))]

    def active(self, iid: str) -> dict[str, Any] | None:
        rows = self.storage.query(
            "SELECT id FROM {t:jobs} WHERE iid=? AND state IN (%s) ORDER BY created DESC LIMIT 1"
            % ", ".join("?" * len(ACTIVE)), (iid, *ACTIVE))
        return self.get(rows[0][0]) if rows else None

    def all_active(self) -> list[dict[str, Any]]:
        rows = self.storage.query("SELECT id FROM {t:jobs} WHERE state IN (%s)" % ", ".join("?" * len(ACTIVE)), ACTIVE)
        return [item for item in (self.get(row[0]) for row in rows) if item]

    def log(self, job_id: str, since: int = 0) -> dict[str, Any]:
        rows = self.storage.query("SELECT seq, at, text FROM {t:job_log} WHERE job_id=? AND seq>=? ORDER BY seq",
                                  (job_id, max(0, since)))
        lines = [{"seq": seq, "at": at, "text": text} for seq, at, text in rows]
        return {"job": job_id, "lines": lines, "next": (lines[-1]["seq"] + 1) if lines else max(0, since)}

    def log_size(self, job_id: str) -> int:
        rows = self.storage.query("SELECT COALESCE(MAX(seq) + 1, 0) FROM {t:job_log} WHERE job_id=?", (job_id,))
        return int(rows[0][0]) if rows else 0

    # --- запись ---------------------------------------------------------------

    def create(self, job_id: str, iid: str, texts: list[str], author: str = "", boot_before: str = "",
               machine_id: str = "") -> dict[str, Any]:
        now = time.time()
        with self._lock, self.storage.transaction():
            self.storage.execute(
                "INSERT INTO {t:jobs}(id, iid, created, author, state, total, boot_before, machine_id) "
                "VALUES (?, ?, ?, ?, 'scheduled', ?, ?, ?)",
                (job_id, iid, now, _clip(author), len(texts), boot_before, machine_id), notify=False)
            self.storage.execute("INSERT INTO {t:job_steps}(job_id, idx, text) VALUES (?, ?, ?)",
                                 [(job_id, index, _clip(text)) for index, text in enumerate(texts)], many=True,
                                 notify=False)
            self._prune(iid)
        return self._emit(job_id)

    def _prune(self, iid: str) -> None:
        old = self.storage.query("SELECT id FROM {t:jobs} WHERE iid=? AND state NOT IN (%s) ORDER BY created DESC"
                                 % ", ".join("?" * len(ACTIVE)), (iid, *ACTIVE))[KEEP_PER_HOST:]
        if old:
            self.storage.execute("DELETE FROM {t:jobs} WHERE id=?", [(row[0],) for row in old], many=True,
                                 notify=False)

    def update(self, job_id: str, **fields: Any) -> dict[str, Any] | None:
        """Поля записи задания (state, step, failed_step, error, boot_before, machine_id)."""
        allowed = {"state", "step", "failed_step", "error", "boot_before", "machine_id", "acknowledged"}
        values = {key: value for key, value in fields.items() if key in allowed}
        if "state" in values and values["state"] not in STATES:
            raise ValueError("Неизвестное состояние задания")
        if "error" in values:
            values["error"] = _clip(values["error"])
        with self._lock:
            current = self.get(job_id, steps=False)
            if current is None:
                return None
            if current["state"] in FINAL and values.get("state") in ACTIVE:
                values.pop("state")
            if values.get("state") in FINAL and current["state"] not in FINAL:
                values["finished"] = time.time()
            changed = {key: value for key, value in values.items() if current.get(key) != value}
            if not changed:
                return None
            self.storage.execute("UPDATE {t:jobs} SET %s WHERE id=?" % ", ".join(f"{key}=?" for key in changed),
                                 (*changed.values(), job_id), notify=False)
        return self._emit(job_id)

    def set_steps(self, job_id: str, states: dict[int, tuple[str, str]]) -> dict[str, Any] | None:
        """Состояния шагов {номер: (состояние, ошибка)}; событие - только если что-то изменилось."""
        with self._lock:
            current = {item["index"]: (item["state"], item["error"]) for item in (self.get(job_id) or {}).get("steps", [])}
            rows = [(state if state in STEP_STATES else "pending", _clip(error), job_id, index)
                    for index, (state, error) in states.items()
                    if index in current and current[index] != (state, _clip(error))]
            if not rows:
                return None
            self.storage.execute("UPDATE {t:job_steps} SET state=?, error=? WHERE job_id=? AND idx=?", rows, many=True,
                                 notify=False)
        return self._emit(job_id)

    def add_log(self, job_id: str, lines: list[str], replace: bool = False) -> None:
        """Строки журнала задания (replace - журнал целиком, с раздела EFI хоста). Файл на разделе EFI
        Recovery пишет после шагов, поэтому последние строки, полученные по ходу, бывают только у ядра:
        журнал ядра, который начинается строками файла и длиннее его, остаётся."""
        lines = [_clip_line(line) for line in lines if str(line).strip()]
        with self._lock, self.storage.transaction():
            if replace:
                current = [row[0] for row in self.storage.query(
                    "SELECT text FROM {t:job_log} WHERE job_id=? ORDER BY seq", (job_id,))]
                if len(current) >= len(lines) and current[:len(lines)] == lines:
                    lines, replace = [], False
                else:
                    self.storage.execute("DELETE FROM {t:job_log} WHERE job_id=?", (job_id,), notify=False)
            start = self.log_size(job_id)
            room = max(0, LOG_LIMIT - start)
            now = time.time()
            rows = [(job_id, start + i, now, text) for i, text in enumerate(lines[-room:] if room else [])]
            if rows:
                self.storage.execute("INSERT INTO {t:job_log}(job_id, seq, at, text) VALUES (?, ?, ?, ?)", rows,
                                     many=True, notify=False)
        if rows or replace:
            record = self.get(job_id)
            if record:
                self._publish("partitions.job", {"job": record, "lines": [r[3] for r in rows], "replace": replace})

    def acknowledge(self, job_id: str) -> dict[str, Any] | None:
        current = self.get(job_id, steps=False)
        if current is None:
            return None
        if current["state"] in ACTIVE:
            self.update(job_id, state="cancelled", error="Оператор перестал ждать задание: что с хостом, неизвестно")
        self.update(job_id, acknowledged=1)
        return self.get(job_id)

    def remove(self, iid: str, ids: list[str]) -> list[str]:
        """Удалить записи законченных заданий хоста вместе с шагами и журналами; идущие и чужие остаются.
        Непросмотренный итог сначала отмечается: по этому событию программы снимают отметку хоста."""
        done = []
        for job_id in dict.fromkeys(ids):
            record = self.get(job_id, steps=False)
            if record is not None and record["iid"] == iid and record["state"] in FINAL:
                self.update(job_id, acknowledged=1)
                done.append(job_id)
        if done:
            with self._lock:
                self.storage.execute("DELETE FROM {t:jobs} WHERE id=?", [(job_id,) for job_id in done], many=True,
                                     notify=False)
        return done

    def _emit(self, job_id: str) -> dict[str, Any]:
        record = self.get(job_id) or {}
        if record:
            self._publish("partitions.job", {"job": record, "lines": []})
        return record
