"""Задания агентов: запуск задачи на нескольких агентах, подпись, выдача агенту, приём вывода и итога.

Запуск (`agent_runs`) - одна задача с подставленными параметрами, задание (`agent_jobs`) - её выполнение на
одном агенте. Шаги - только команды SSH (текст для `sh -c`): агент не передаёт файлы и не обращается к
программе. Значения параметров `param1..N` задачи ядро требует все (пустое значение - отказ), описание
`file:...` агентам не подходит (файл лежит на компьютере оператора).

Задание получает только агент с отметкой `allow_jobs` (вкладка «Агент» свойств хоста), в ответе на отчёт.
Задание подписывает ключ Ed25519 сервера агентов (тот, из которого сделан закреплённый сертификат): агент
проверяет подпись открытым ключом из сертификата, номер агента, задания, срок и хэш шагов, и только потом
выполняет. Вывод и итог агент присылает `POST /jobs/{id}` порциями с номером (повтор отбрасывается), ответ
несёт `cancel`. Состояния: queued, sent, running, done (код 0), failed (код не 0), error (агент не смог),
cancelled, expired (не взято до срока). Агент, замолчавший во время выполнения, - error.
"""

from __future__ import annotations

import base64
import hashlib
import logging
import threading
import time
import uuid
from typing import Any

from core.agents import tables
from core.errors import Forbidden, Invalid, NotFound
from protocol import __version__
from protocol.agents import AGENT_UPDATE_TASK, CLOCK_SKEW, DEADLINE_EXPIRED

log = logging.getLogger(__name__)

JOBS_EVENT = "agents.jobs"
# Ограничена только выданная копия. Бессрочное задание остаётся в очереди до получения.
DELIVERY_TTL_SEC = 15 * 60
# Наибольшее ожидание агента, которое задаёт человек (запуск и расписание), минут.
WAIT_MAX_MIN = 24 * 60
# Выполняющееся задание без вестей от агента дольше этого - потеряно.
LOST_SEC = 180
OUTPUT_LIMIT = 1024 * 1024
CHUNK_LIMIT = 256 * 1024
DEFAULT_TIMEOUT = 600.0
MAX_TIMEOUT = 3600.0
KEEP_SEC = 30 * 24 * 3600
CLEAN_BATCH = 50
LIST_LIMIT = 200
MAX_STEPS = 200
ACTIVE = ("queued", "sent", "running")
FINAL = ("done", "failed", "error", "cancelled", "expired")
SIGN_PREFIX = "dno-job1"


def steps_hash(steps: list[str]) -> str:
    return hashlib.sha256("\0".join(steps).encode("utf-8")).hexdigest()


def sign_message(agent_id: str, job_id: str, expires: int, timeout: int, steps: list[str]) -> bytes:
    """Подписываемые данные задания (агент собирает их так же)."""
    return "\n".join((SIGN_PREFIX, agent_id, job_id, str(expires), str(timeout), steps_hash(steps))).encode("utf-8")


def compile_task(task: dict[str, Any], params: Any) -> tuple[list[str], float]:
    """Шаги задачи для агента: тексты команд SSH с подставленными параметрами и срок выполнения."""
    from core.commands.model import Command, CommandType

    if not isinstance(task, dict):
        raise Invalid("Задача не найдена")
    if params is not None and not isinstance(params, dict):
        raise Invalid("Параметры должны быть объектом")
    if task.get("iid") == AGENT_UPDATE_TASK:
        from core.agents.update import update_step

        if params:
            raise Invalid("У обновления агента нет параметров")
        return [update_step()], DEFAULT_TIMEOUT
    descriptions = [str(item) for item in task.get("params") or []]
    values = {str(key): "" if value is None else str(value) for key, value in (params or {}).items()}
    missing = []
    for number, description in enumerate(descriptions, 1):
        if description.startswith("file:"):
            raise Invalid(f"Параметр «{description[5:] or number}» - файл: агентам файлы не передаются")
        if not values.get(f"param{number}", "").strip():
            missing.append(description or f"param{number}")
    if missing:
        raise Invalid("Не заданы значения параметров: " + ", ".join(missing))
    steps: list[str] = []
    for raw in task.get("commands") or []:
        command = Command(raw)
        if command.commandType != CommandType.SSH:
            raise Invalid("Агент выполняет только шаги SSH; в задаче есть шаг «%s»" % command.commandType)
        command.replace_params(values)
        if command.text.strip():
            steps.append(command.text)
    if not steps:
        raise Invalid("В задаче нет команд для агента")
    if len(steps) > MAX_STEPS:
        raise Invalid(f"Шагов больше {MAX_STEPS}")
    timeout = task.get("timeout")
    timeout = float(timeout) if isinstance(timeout, (int, float)) and timeout > 0 else DEFAULT_TIMEOUT
    return steps, min(timeout, MAX_TIMEOUT)


class AgentJobs:
    """Запуски и задания агентов (часть AgentService)."""

    def __init__(self, service: Any) -> None:
        self._service = service
        self._lock = threading.RLock()
        self._runs: set[str] = set()
        self._last_clean = 0.0

    @property
    def _db(self):
        return self._service._db

    def _mark(self, run_id: str) -> None:
        with self._lock:
            self._runs.add(run_id)

    def flush_events(self) -> None:
        with self._lock:
            runs, self._runs = sorted(self._runs), set()
        if runs:
            try:
                self._service._publish(JOBS_EVENT, {"run_ids": runs})
            except Exception:  # noqa: BLE001
                log.debug("Задания агентов: ошибка публикации события", exc_info=True)

    # --- Запуск ------------------------------------------------------------------------

    def start_run(self, task: dict[str, Any], params: Any, agent_ids: list[str], author: str = "",
                  wait_min: Any = None) -> dict[str, Any]:
        """Запуск сейчас; `wait_min` - сколько задание ждёт агента (0 или отсутствие срока - бессрочно)."""
        if wait_min is not None and (type(wait_min) is not int or not 0 <= wait_min <= WAIT_MAX_MIN):
            raise Invalid(f"Ожидание агента в минутах - от 0 до {WAIT_MAX_MIN}")
        steps, timeout = compile_task(task, params)
        expires = time.time() + wait_min * 60 if wait_min else 0
        return self._create(str(task.get("iid") or ""), str(task.get("name") or ""), steps, timeout, agent_ids,
                            author, expires=expires)

    def _eligible(self, agent_ids: list[str]) -> tuple[list[tuple[dict, dict]], list[dict[str, Any]]]:
        """Агенты, которым можно дать задание, и отказы с причиной."""
        hosts = {host["iid"]: host for host in self._service._hosts.hosts()}
        accepted, skipped = [], []
        seen: set[str] = set()
        for agent_id in agent_ids:
            if agent_id in seen:
                continue
            seen.add(agent_id)
            row = tables.read_row(self._db, agent_id) if isinstance(agent_id, str) else None
            host = hosts.get((row or {}).get("host_iid") or "")
            title = (host or {}).get("name") or (row or {}).get("hostname") or str(agent_id)
            if row is None:
                skipped.append({"agent_id": agent_id, "host_name": title, "reason": "Агент не найден"})
            elif row["state"] != "approved" or host is None:
                skipped.append({"agent_id": agent_id, "host_name": title, "reason": "Агент не привязан к хосту"})
            elif not row["allow_jobs"]:
                skipped.append({"agent_id": agent_id, "host_name": title,
                                "reason": "Выполнение задач для агента не разрешено"})
            else:
                accepted.append((row, host))
        return accepted, skipped

    @staticmethod
    def _insert_jobs(conn, run_id: str, accepted: list[tuple[dict, dict]], now: float,
                     expires: float = 0) -> None:
        conn.executemany(
            "INSERT INTO agent_jobs(job_id, run_id, agent_id, host_iid, host_name, status, expires, created) "
            "VALUES(?, ?, ?, ?, ?, 'queued', ?, ?)",
            [(uuid.uuid4().hex, run_id, row["agent_id"], host["iid"], host.get("name") or "",
              expires, now) for row, host in accepted])

    def _create(self, task_iid: str, name: str, steps: list[str], timeout: float, agent_ids: list[str],
                author: str, *, expires: float = 0, schedule_id: str | None = None,
                skipped: list[dict[str, Any]] | None = None) -> dict[str, Any]:
        """Запуск на агентах. `expires` - срок ожидания агента (0 или отсутствие срока - бессрочно), `schedule_id` -
        расписание, создавшее запуск, `skipped` - отказы, найденные вызывающим (идут в ответ и в отказ)."""
        earlier = list(skipped or [])
        if not agent_ids and not earlier:
            raise Invalid("Не выбраны агенты")
        accepted, refused = self._eligible(agent_ids)
        refused = earlier + refused
        if not accepted:
            raise Invalid(refused[0]["reason"] if len(refused) == 1 else "Нет агентов, которым можно дать задачу")
        now = time.time()
        run_id = uuid.uuid4().hex
        updating = task_iid == AGENT_UPDATE_TASK
        target = self._service._script_hash() if updating else None
        with self._db.transaction() as conn:
            conn.execute("INSERT INTO agent_runs(run_id, task_iid, task_name, timeout, author, created, schedule_id, "
                         "update_version, update_hash) VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?)",
                         (run_id, task_iid, name, timeout, author, now, schedule_id,
                          __version__ if updating else None, target))
            conn.executemany("INSERT INTO agent_run_steps(run_id, position, text) VALUES(?, ?, ?)",
                             [(run_id, position, text) for position, text in enumerate(steps)])
            self._insert_jobs(conn, run_id, accepted, now, expires)
        self._mark(run_id)
        self.flush_events()
        return {"run_id": run_id, "started": len(accepted), "skipped": refused}

    def change_hosts(self, run_id: str, add: Any = None, remove: Any = None) -> dict[str, Any]:
        """Хосты запуска: добавить агентов (новые задания в очереди) и убрать задания. Убранное выполняющееся
        задание агент прерывает при следующей порции вывода (ядро отвечает ему 404)."""
        self._run_row(run_id)
        add = [] if add is None else add
        remove = [] if remove is None else remove
        if not isinstance(add, list) or not all(isinstance(item, str) for item in add) \
                or not isinstance(remove, list) or not all(isinstance(item, str) for item in remove):
            raise Invalid("add - список agent_id, remove - список job_id")
        current = {job_id: agent_id for job_id, agent_id in self._db.query(
            "SELECT job_id, agent_id FROM agent_jobs WHERE run_id=?", (run_id,))}
        unknown = [job_id for job_id in remove if job_id not in current]
        if unknown:
            raise NotFound("Задание не найдено в этом запуске")
        removing = set(remove)
        staying = {agent_id for job_id, agent_id in current.items() if job_id not in removing and agent_id}
        accepted, skipped = self._eligible([agent_id for agent_id in add if agent_id not in staying])
        for agent_id in add:
            if agent_id in staying:
                skipped.append({"agent_id": agent_id, "host_name": "", "reason": "Хост уже в запуске"})
        if len(current) - len(removing) + len(accepted) <= 0:
            raise Invalid("В запуске должен остаться хотя бы один хост; чтобы убрать всё, удалите запуск")
        now = time.time()
        with self._db.transaction() as conn:
            conn.executemany("DELETE FROM agent_jobs WHERE job_id=?", [(job_id,) for job_id in removing])
            self._insert_jobs(conn, run_id, accepted, now)
        self._mark(run_id)
        self.flush_events()
        return {"added": len(accepted), "removed": len(removing), "skipped": skipped}

    def retry(self, run_id: str, only_failed: bool = True) -> dict[str, Any]:
        """Повторить запуск (по умолчанию на агентах с неудачей): те же шаги, новый запуск."""
        run = self._run_row(run_id)
        steps = [text for (text,) in self._db.query(
            "SELECT text FROM agent_run_steps WHERE run_id=? ORDER BY position", (run_id,))]
        bad = ("failed", "error", "expired", "cancelled") if only_failed else FINAL
        agents = [agent_id for (agent_id,) in self._db.query(
            f"SELECT agent_id FROM agent_jobs WHERE run_id=? AND agent_id IS NOT NULL AND status IN "
            f"({', '.join('?' * len(bad))})", (run_id, *bad))]
        if not agents:
            raise Invalid("Нет заданий для повтора")
        if run["task_iid"] == AGENT_UPDATE_TASK:
            steps, _ = compile_task({"iid": AGENT_UPDATE_TASK}, None)
        return self._create(run["task_iid"], run["task_name"], steps, run["timeout"], agents, run["author"])

    def cancel(self, run_id: str) -> int:
        self._run_row(run_id)
        now = time.time()
        with self._db.transaction() as conn:
            count = conn.execute(
                "UPDATE agent_jobs SET status='cancelled', finished=?, updated=?, error='Отменено оператором' "
                "WHERE run_id=? AND status IN ('queued', 'sent', 'running')", (now, now, run_id)).rowcount
        if count:
            self._mark(run_id)
            self.flush_events()
        return count

    def delete(self, run_id: str) -> None:
        self._run_row(run_id)
        if self._db.query("SELECT 1 FROM agent_jobs WHERE run_id=? AND status IN ('queued', 'sent', 'running')",
                          (run_id,)):
            raise Invalid("Запуск ещё идёт: сначала отмените его")
        with self._db.transaction() as conn:
            conn.execute("DELETE FROM agent_runs WHERE run_id=?", (run_id,))
        self._mark(run_id)
        self.flush_events()

    # --- Чтение ------------------------------------------------------------------------

    def _run_row(self, run_id: str) -> dict[str, Any]:
        names = ("run_id", "task_iid", "task_name", "timeout", "author", "created", "schedule_id")
        rows = self._db.query(f"SELECT {', '.join(names)} FROM agent_runs WHERE run_id=?", (run_id,))
        if not rows:
            raise NotFound("Запуск не найден")
        return dict(zip(names, rows[0]))

    def run_state(self, run_id: str) -> str:
        """Состояние запуска (как в списке запусков); пусто - запуска нет."""
        counts = {status: number for status, number in self._db.query(
            "SELECT status, COUNT(*) FROM agent_jobs WHERE run_id=? GROUP BY status", (run_id,))}
        return self._state(counts) if counts else ""

    def busy_hosts(self, schedule_id: str) -> set[str]:
        """Хосты, на которых задание запуска этого расписания ещё не завершено."""
        return {host for (host,) in self._db.query(
            "SELECT DISTINCT j.host_iid FROM agent_jobs j JOIN agent_runs r USING(run_id) WHERE r.schedule_id=? "
            "AND j.status IN ('queued', 'sent', 'running') AND j.host_iid IS NOT NULL", (schedule_id,))}

    @staticmethod
    def _state(counts: dict[str, int]) -> str:
        if any(counts.get(name) for name in ACTIVE):
            return "running" if counts.get("running") or counts.get("sent") else "queued"
        if any(counts.get(name) for name in ("failed", "error", "expired")):
            return "failed"
        if counts.get("cancelled"):
            return "cancelled"
        return "done"

    def runs(self) -> list[dict[str, Any]]:
        """Запуски, новые выше, со счётчиками по состояниям."""
        items = [dict(zip(("run_id", "task_iid", "task_name", "author", "created", "schedule_id"), row))
                 for row in self._db.query(
            "SELECT run_id, task_iid, task_name, author, created, schedule_id FROM agent_runs "
            "WHERE run_id IN (SELECT run_id FROM agent_runs ORDER BY created DESC, rowid DESC LIMIT ?) "
            "OR run_id IN (SELECT run_id FROM agent_jobs WHERE status IN ('queued', 'sent', 'running')) "
            "ORDER BY created DESC, rowid DESC", (LIST_LIMIT,))]
        counts: dict[str, dict[str, int]] = {}
        for run_id, status, number in self._db.query(
                "SELECT run_id, status, COUNT(*) FROM agent_jobs GROUP BY run_id, status"):
            counts.setdefault(run_id, {})[status] = number
        for item in items:
            current = counts.get(item["run_id"], {})
            item["counts"] = current
            item["total"] = sum(current.values())
            item["state"] = self._state(current)
        return items

    def run(self, run_id: str) -> dict[str, Any]:
        run = self._run_row(run_id)
        if run["task_iid"] == AGENT_UPDATE_TASK:
            steps = ["Обновление агента из пакета ядра"]
        else:
            steps = [text for (text,) in self._db.query(
                "SELECT text FROM agent_run_steps WHERE run_id=? ORDER BY position", (run_id,))]
        names = ("job_id", "agent_id", "host_iid", "host_name", "status", "exit_code", "error", "created", "started",
                 "finished", "truncated", "expires")
        jobs = [dict(zip(names, row)) for row in self._db.query(
            f"SELECT {', '.join(names)} FROM agent_jobs WHERE run_id=? ORDER BY host_name COLLATE NOCASE, rowid",
            (run_id,))]
        counts: dict[str, int] = {}
        for job in jobs:
            job["truncated"] = bool(job["truncated"])
            # Старые агенты передают только текст отказа. Время приёма ответа фиксирует ядро.
            job["deadline_issue"] = ""
            if job["status"] == "expired":
                job["deadline_issue"] = DEADLINE_EXPIRED
            elif job["status"] == "error" and job["error"] == "срок задания истёк":
                early = not job["expires"] or 0 < job["finished"] < int(job["expires"])
                job["deadline_issue"] = CLOCK_SKEW if early else DEADLINE_EXPIRED
            counts[job["status"]] = counts.get(job["status"], 0) + 1
        return {**run, "steps": steps, "jobs": jobs, "counts": counts, "total": len(jobs),
                "state": self._state(counts)}

    def host_names(self, run_ids: list[str],
                   trails: dict[str, list[str]] | None = None) -> dict[str, list[list[str]]]:
        """Хосты запусков по алфавиту пути (подпись и поиск в списке запусков): путь списком, папки и имя;
        `trails` - пути хостов по дереву по iid, без пути - имя, сохранённое в задании."""
        found: dict[str, list[list[str]]] = {run_id: [] for run_id in run_ids}
        for start in range(0, len(run_ids), 400):
            part = run_ids[start:start + 400]
            for run_id, iid, name in self._db.query(
                    f"SELECT run_id, host_iid, host_name FROM agent_jobs WHERE run_id IN ({', '.join('?' * len(part))}) "
                    "ORDER BY rowid", tuple(part)):
                found[run_id].append(list((trails or {}).get(iid or "") or [name or ""]))
        for names in found.values():
            names.sort(key=lambda trail: " / ".join(trail).casefold())
        return found

    def output(self, job_id: str, since: int = 0) -> dict[str, Any]:
        """Вывод задания после порции `since` (клиент дочитывает по номеру)."""
        found = self._db.query(
            "SELECT j.last_seq, j.truncated, j.status, r.task_iid, r.update_version, j.update_from, "
            "j.started, j.finished, j.error FROM agent_jobs j JOIN agent_runs r USING(run_id) WHERE j.job_id=?",
            (job_id,))
        if not found:
            raise NotFound("Задание не найдено")
        rows = self._db.query("SELECT seq, text FROM agent_job_output WHERE job_id=? AND seq>? ORDER BY seq",
                              (job_id, max(0, int(since))))
        last_seq, truncated, status, task, version, previous, started, finished, error = found[0]
        seq = rows[-1][0] if rows else max(0, int(since))
        text = "".join(chunk for _, chunk in rows)
        if task == AGENT_UPDATE_TASK:
            from core.agents.update import report_text

            # Старые запуски содержат команду в первой порции. Базу при чтении не меняем.
            text = report_text(text)
            # Итог ядра идёт отдельной порцией после последней порции агента.
            if status in FINAL and seq <= last_seq:
                seq = last_seq + 1
                if status == "done":
                    if started == finished and not last_seq and previous is None:
                        result = f"Агент версии {version} уже актуален. Установка не требуется."
                    else:
                        versions = f"{previous} → {version}" if previous and previous != version else version
                        result = f"Обновление подтверждено агентом. Версия: {versions}"
                else:
                    result = error or "Не удалось обновить агент."
                if text and not text.endswith("\n"):
                    text += "\n"
                text += result + "\n"
        return {"seq": seq, "text": text, "truncated": bool(truncated), "status": status}

    # --- Сторона агента ----------------------------------------------------------------

    def update_package(self, agent: dict[str, Any], job_id: str) -> dict[str, str]:
        """Выдать RPM только получателю активного задания обновления."""
        from core.agents.rpm import bundled_package

        if not (agent["allow_jobs"] and agent["state"] == "approved" and agent["host_iid"]):
            raise Forbidden("Обновление агента запрещено")
        _, data = bundled_package()
        now = time.time()
        with self._db.transaction() as conn:
            row = conn.execute(
                "SELECT j.run_id, r.update_version, r.update_hash FROM agent_jobs j JOIN agent_runs r USING(run_id) "
                "WHERE j.job_id=? AND j.agent_id=? AND j.host_iid=? AND r.task_iid=? "
                "AND ((j.status='sent' AND (j.expires=0 OR j.expires>?)) OR j.status='running')",
                (job_id, agent["agent_id"], agent["host_iid"], AGENT_UPDATE_TASK, now)).fetchone()
            if not row:
                raise NotFound("Активное задание обновления не найдено")
            if row[1] != __version__ or row[2] != self._service._script_hash():
                raise Invalid("Пакет ядра изменился. Повторите запуск обновления.")
            # Служба может перезапуститься раньше, чем старый агент пришлёт итог шага.
            conn.execute("UPDATE agent_jobs SET status='running', started=CASE WHEN started=0 THEN ? ELSE started END, "
                         "update_from=COALESCE(update_from, ?), updated=? WHERE job_id=?",
                         (now, agent["version"], now, job_id))
        self._mark(row[0])
        return {"rpm": base64.b64encode(data).decode("ascii")}

    def _confirm_update(self, agent: dict[str, Any], now: float) -> bool:
        """До подтверждения установки не выдавать другие задания этой машине."""
        active = self._db.query(
            "SELECT j.job_id, j.run_id, j.host_iid, r.update_version, r.update_hash "
            "FROM agent_jobs j JOIN agent_runs r USING(run_id) "
            "WHERE j.agent_id=? AND j.status='running' AND r.task_iid=?",
            (agent["agent_id"], AGENT_UPDATE_TASK))
        for job_id, run_id, host, version, digest in active:
            if (host, version, digest) != (agent["host_iid"], agent["version"], agent["script_hash"]):
                return False
            with self._db.transaction() as conn:
                conn.execute("UPDATE agent_jobs SET status='done', exit_code=0, finished=?, updated=? "
                             "WHERE job_id=? AND status='running'", (now, now, job_id))
            self._mark(run_id)
        return True

    def dispatch(self, row: dict[str, Any], *, report_ms: int = 0) -> list[dict[str, Any]]:
        """Задание для агента в ответ на отчёт (не больше одного: агент выполняет по одному)."""
        if not (row["allow_jobs"] and row["state"] == "approved" and row["host_iid"]):
            return []
        now = time.time()
        if not self._confirm_update(row, now):
            return []
        found = self._db.query(
            "SELECT j.job_id, j.run_id, j.expires, r.timeout, r.task_iid, r.update_version, r.update_hash "
            "FROM agent_jobs j JOIN agent_runs r USING(run_id) "
            "WHERE j.agent_id=? AND j.status IN ('queued', 'sent') AND (j.expires=0 OR j.expires>?) ORDER BY j.created, j.rowid "
            "LIMIT 1", (row["agent_id"], now))
        if not found:
            return []
        job_id, run_id, expires, timeout, task_iid, version, digest = found[0]
        updating = task_iid == AGENT_UPDATE_TASK
        if updating and (version, digest) == (row["version"], row["script_hash"]):
            # Уже актуален по свежему отчёту, включая периодическую проверку.
            with self._db.transaction() as conn:
                conn.execute("UPDATE agent_jobs SET status='done', started=?, finished=?, updated=?, exit_code=0 "
                             "WHERE job_id=? AND status IN ('queued','sent')", (now, now, now, job_id))
            self._mark(run_id)
            return []
        steps = [text for (text,) in self._db.query(
            "SELECT text FROM agent_run_steps WHERE run_id=? ORDER BY position", (run_id,))]
        if updating:
            steps = [step.replace("@JOB_ID@", job_id) for step in steps]
        if not expires:
            # Агенты v1 проверяют абсолютное время по своим часам. Номер свежего отчёта -
            # время хоста в мс. Не позволяем ему вынести срок за пределы допустимых суток.
            issued = report_ms // 1000
            latest = int(now) + WAIT_MAX_MIN * 60
            expires = min(max(int(now), issued) + DELIVERY_TTL_SEC, latest)
        message = sign_message(row["agent_id"], job_id, int(expires), int(timeout), steps)
        signature = base64.b64encode(self._service.ensure_private_key().sign(message)).decode("ascii")
        with self._db.transaction() as conn:
            changed = conn.execute("UPDATE agent_jobs SET status='sent', updated=? WHERE job_id=? AND status='queued'",
                                   (now, job_id)).rowcount
        if changed:
            self._mark(run_id)
        return [{"job_id": job_id, "steps": steps, "timeout": int(timeout), "expires": int(expires),
                 "signature": signature}]

    def receive(self, agent: dict[str, Any], job_id: str, body: Any) -> dict[str, Any]:
        """Порция вывода и итог от агента: {seq, output, done, code, error}; ответ {cancel}."""
        if not isinstance(body, dict):
            raise Invalid("Ожидается объект")
        found = self._db.query("SELECT run_id, agent_id, status, last_seq, output_size, r.task_iid "
                               "FROM agent_jobs JOIN agent_runs r USING(run_id) WHERE job_id=?", (job_id,))
        if not found or found[0][1] != agent["agent_id"]:
            raise NotFound("Задание не найдено")
        run_id, _agent, status, last_seq, size, task_iid = found[0]
        if status == "cancelled":
            return {"cancel": True}
        if status in FINAL:
            return {"cancel": False}
        seq = body.get("seq")
        text = body.get("output", "")
        if type(seq) is not int or seq <= 0 or not isinstance(text, str):
            raise Invalid("Нужны номер порции seq и текст output")
        now = time.time()
        done = body.get("done") is True
        code = body.get("code")
        error = str(body.get("error") or "")[:500]
        update: dict[str, Any] = {"updated": now}
        with self._db.transaction() as conn:
            if seq > last_seq:
                text = text[:CHUNK_LIMIT]
                if task_iid == AGENT_UPDATE_TASK:
                    from core.agents.update import report_text

                    text = report_text(text)
                room = max(0, OUTPUT_LIMIT - size)
                if text and room:
                    kept = text if len(text.encode("utf-8")) <= room else text.encode("utf-8")[:room].decode(
                        "utf-8", "ignore")
                    conn.execute("INSERT INTO agent_job_output(job_id, seq, text) VALUES(?, ?, ?)",
                                 (job_id, seq, kept))
                    update["output_size"] = size + len(kept.encode("utf-8"))
                    if kept != text:
                        update["truncated"] = 1
                elif text:
                    update["truncated"] = 1
                update["last_seq"] = seq
            if status != "running":
                update.update(status="running", started=now)
            # Нулевой код установочного шага означает только запуск отдельной службы.
            if done and not (task_iid == AGENT_UPDATE_TASK and code == 0 and not error):
                if error:
                    update.update(status="error", error=error)
                else:
                    update["status"] = "done" if code == 0 else "failed"
                if type(code) is int:
                    update["exit_code"] = code
                update["finished"] = now
            conn.execute(f"UPDATE agent_jobs SET {', '.join(f'{name}=?' for name in update)} WHERE job_id=?",
                         (*update.values(), job_id))
        self._mark(run_id)
        return {"cancel": False}

    # --- Такт --------------------------------------------------------------------------

    def tick(self) -> None:
        now = time.time()
        runs = {run_id for (run_id,) in self._db.query(
            "SELECT run_id FROM agent_jobs WHERE (status IN ('queued', 'sent') AND expires>0 AND expires<?) "
            "OR (status='running' AND updated<?)", (now, now - LOST_SEC))}
        if runs:
            with self._db.transaction() as conn:
                conn.execute("UPDATE agent_jobs SET status='expired', finished=?, error='Агент не взял задание' "
                             "WHERE status IN ('queued', 'sent') AND expires>0 AND expires<?", (now, now))
                conn.execute("UPDATE agent_jobs SET status='error', finished=?, "
                             "error='Нет подтверждения обновления. Проверьте journalctl -u dno-agent-update' "
                             "WHERE status='running' AND updated<? AND run_id IN "
                             "(SELECT run_id FROM agent_runs WHERE task_iid=?)", (now, now - LOST_SEC, AGENT_UPDATE_TASK))
                conn.execute("UPDATE agent_jobs SET status='error', finished=?, error='Связь с агентом потеряна' "
                             "WHERE status='running' AND updated<?", (now, now - LOST_SEC))
            for run_id in runs:
                self._mark(run_id)
        if now - self._last_clean > 3600:
            self._last_clean = now
            self.clean(now)

    def clean(self, now: float) -> None:
        """Старые завершённые запуски порциями."""
        while True:
            old = [run_id for (run_id,) in self._db.query(
                "SELECT run_id FROM agent_runs WHERE created<? AND NOT EXISTS (SELECT 1 FROM agent_jobs j WHERE "
                "j.run_id=agent_runs.run_id AND (j.status IN ('queued', 'sent', 'running') OR j.finished>=?)) LIMIT ?",
                (now - KEEP_SEC, now - KEEP_SEC, CLEAN_BATCH))]
            if not old:
                return
            with self._db.transaction() as conn:
                conn.executemany("DELETE FROM agent_runs WHERE run_id=?", [(run_id,) for run_id in old])
