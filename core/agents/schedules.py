"""Запланированные и периодические задания агентов: задача сама запускается на хостах один раз в заданное время,
через интервал или по дням недели.

Расписание - задача из редактора задач (удаление задачи удаляет расписание), хосты (агент хоста берётся в момент
запуска: замена агента расписание не ломает, удаление хоста убирает его из расписания), значения параметров и
правило: `once` - один раз в `run_at` (выполненное расписание удаляется, остаётся его запуск; не выполненное -
выключается с причиной), `interval` - каждые `every_min` минут от правки расписания, `weekly` - в заданное время
(местное время компьютера ядра) в выбранные дни недели. `wait_min` - сколько задание ждёт агента (хост выключен, агент не на
связи) и насколько может опоздать сам запуск: срок, пропущенный, пока ядро не работало, выполняется сразу после
запуска ядра, если он наступил не раньше `wait_min` назад, иначе пропускается (итог - `last_error`).

При `wait_min=0` ожидание не ограничено, после простоя выполняется только последний запуск.

Запуск по расписанию - обычный запуск (`agent_runs.schedule_id`, автор «по расписанию»): его видно в списке
запусков, его можно отменить и повторить. Хост, на котором задание прежнего запуска этого расписания ещё не
завершено, новый запуск пропускает. Следующий срок не хранится: он вычисляется из `last_due` (срок последнего
разобранного запуска) и правила; правка правила и включение отсчитывают заново от времени правки.
"""

from __future__ import annotations

import logging
import math
import re
import threading
import time
import uuid
from datetime import date, datetime, timedelta
from datetime import time as day_time
from typing import Any

from core.agents.jobs import WAIT_MAX_MIN, compile_task
from protocol.agents import AGENT_UPDATE_TASK
from core.errors import CoreError, Invalid, NotFound

log = logging.getLogger(__name__)

SCHEDULES_EVENT = "agents.schedules"
KINDS = ("once", "interval", "weekly")
EVERY_RANGE = (5, 30 * 24 * 60)
WAIT_RANGE = (0, WAIT_MAX_MIN)
DEFAULT_WAIT = 0
ALL_DAYS = 0b1111111
AUTHOR = "по расписанию"
AUTHOR_MANUAL = "по расписанию (вручную)"
# Поля запроса окна (POST и PATCH /agents/schedules).
FIELDS = ("task_iid", "host_iids", "params", "enabled", "kind", "run_at", "every_min", "at_time", "weekdays",
          "wait_min")
_RULE = ("kind", "run_at", "every_min", "at_min", "weekdays")
_COLUMNS = ("schedule_id", "task_iid", "enabled", "kind", "run_at", "every_min", "at_min", "weekdays", "wait_min",
            "last_due", "last_run_id", "last_error", "last_skipped", "created")
_TIME = re.compile(r"^(\d{1,2}):(\d{2})$")
# Часы компьютера переведены назад дальше этого: отсчёт начинается заново.
CLOCK_BACK_SEC = 60


def _moment(day: date, minutes: int) -> float:
    return datetime.combine(day, day_time(minutes // 60, minutes % 60)).timestamp()


def next_due(rule: dict[str, Any], after: float) -> float:
    """Ближайший срок правила строго после `after` (math.inf - сроков больше нет)."""
    if rule["kind"] == "once":
        return rule["run_at"] if rule["run_at"] > after else math.inf
    if rule["kind"] == "interval":
        return after + rule["every_min"] * 60
    start = datetime.fromtimestamp(after).date()
    for shift in range(9):
        day = start + timedelta(days=shift)
        if rule["weekdays"] & (1 << day.weekday()):
            moment = _moment(day, rule["at_min"])
            if moment > after:
                return moment
    raise Invalid("Не выбраны дни недели")


def latest_due(rule: dict[str, Any], after: float, now: float) -> float | None:
    """Последний срок правила в промежутке (after, now]; None - срок ещё не наступил."""
    if next_due(rule, after) > now:
        return None
    if rule["kind"] == "once":
        return rule["run_at"]
    if rule["kind"] == "interval":
        step = rule["every_min"] * 60
        return after + (now - after) // step * step
    today = datetime.fromtimestamp(now).date()
    for shift in range(9):
        day = today - timedelta(days=shift)
        if rule["weekdays"] & (1 << day.weekday()):
            moment = _moment(day, rule["at_min"])
            if after < moment <= now:
                return moment
    return None


def parse_time(value: Any) -> int:
    """«ЧЧ:ММ» - минуты от полуночи."""
    found = _TIME.match(value.strip()) if isinstance(value, str) else None
    if not found or int(found.group(1)) > 23 or int(found.group(2)) > 59:
        raise Invalid("Время запуска - ЧЧ:ММ")
    return int(found.group(1)) * 60 + int(found.group(2))


def time_text(minutes: int) -> str:
    return f"{minutes // 60:02d}:{minutes % 60:02d}"


def days_mask(value: Any) -> int:
    """Дни недели списком номеров (1 - понедельник, 7 - воскресенье) - маска."""
    if not isinstance(value, list) or not value or not all(type(day) is int and 1 <= day <= 7 for day in value):
        raise Invalid("Дни недели - непустой список номеров от 1 (понедельник) до 7 (воскресенье)")
    mask = 0
    for day in value:
        mask |= 1 << (day - 1)
    return mask


def days_list(mask: int) -> list[int]:
    return [day + 1 for day in range(7) if mask & (1 << day)]


def _in_range(value: Any, bounds: tuple[int, int], text: str) -> int:
    if type(value) is not int or not bounds[0] <= value <= bounds[1]:
        raise Invalid(f"{text} - от {bounds[0]} до {bounds[1]}")
    return value


def _skipped_text(skipped: list[dict[str, Any]]) -> str:
    return "; ".join(f"{item.get('host_name') or item.get('agent_id') or '?'}: {item.get('reason') or ''}"
                     for item in skipped)[:2000]


class AgentSchedules:
    """Расписания заданий агентов (часть AgentService); такт - поток agents-tick."""

    def __init__(self, service: Any) -> None:
        self._service = service
        self._lock = threading.RLock()

    @property
    def _db(self):
        return self._service._db

    @property
    def _jobs(self):
        return self._service.jobs

    def _publish(self, schedule_ids: list[str]) -> None:
        if not schedule_ids:
            return
        try:
            self._service._publish(SCHEDULES_EVENT, {"schedule_ids": sorted(schedule_ids)})
        except Exception:  # noqa: BLE001
            log.debug("Расписание агентов: ошибка публикации события", exc_info=True)

    # --- Чтение ------------------------------------------------------------------------

    def _rows(self, schedule_id: str | None = None, *, enabled_only: bool = False) -> list[dict[str, Any]]:
        where, params = [], []
        if schedule_id is not None:
            where.append("schedule_id=?")
            params.append(schedule_id)
        if enabled_only:
            where.append("enabled=1")
        sql = f"SELECT {', '.join(_COLUMNS)} FROM agent_schedules"
        if where:
            sql += " WHERE " + " AND ".join(where)
        rows = [dict(zip(_COLUMNS, values)) for values in self._db.query(sql + " ORDER BY created, rowid",
                                                                        tuple(params))]
        for row in rows:
            if row["task_iid"] is None:
                row["task_iid"] = AGENT_UPDATE_TASK
            row["enabled"] = bool(row["enabled"])
            row["last_run_id"] = row["last_run_id"] or ""
        return rows

    def _children(self, rows: list[dict[str, Any]]) -> list[dict[str, Any]]:
        """Хосты и параметры строк расписаний."""
        found = {row["schedule_id"]: row for row in rows}
        for row in rows:
            row["host_iids"], row["params"] = [], {}
        if not rows:
            return rows
        for schedule_id, host in self._db.query(
                "SELECT schedule_id, host_iid FROM agent_schedule_hosts ORDER BY schedule_id, position"):
            if schedule_id in found:
                found[schedule_id]["host_iids"].append(host)
        for schedule_id, name, value in self._db.query(
                "SELECT schedule_id, name, value FROM agent_schedule_params ORDER BY schedule_id, name"):
            if schedule_id in found:
                found[schedule_id]["params"][name] = value
        return rows

    def _row(self, schedule_id: str) -> dict[str, Any]:
        rows = self._children(self._rows(schedule_id))
        if not rows:
            raise NotFound("Расписание не найдено")
        return rows[0]

    def _public(self, row: dict[str, Any], names: dict[str, str]) -> dict[str, Any]:
        task = self._service.agent_task(row["task_iid"]) or {}
        last_run, created, state = row["last_run_id"], 0.0, ""
        if last_run:
            found = self._db.query("SELECT created FROM agent_runs WHERE run_id=?", (last_run,))
            created = found[0][0] if found else 0.0
            state = self._jobs.run_state(last_run)
        next_run = 0.0
        if row["enabled"]:
            try:
                next_run = next_due(row, row["last_due"])
            except Invalid:
                next_run = 0.0
            if math.isinf(next_run):
                next_run = 0.0
        return {
            "schedule_id": row["schedule_id"], "task_iid": row["task_iid"], "task_name": task.get("name") or "",
            "enabled": row["enabled"], "kind": row["kind"], "run_at": row["run_at"], "every_min": row["every_min"],
            "at_time": time_text(row["at_min"]), "weekdays": days_list(row["weekdays"]), "wait_min": row["wait_min"],
            "host_iids": list(row["host_iids"]),
            "hosts": [{"iid": iid, "name": names.get(iid, iid)} for iid in row["host_iids"]],
            "params": dict(row["params"]), "next_run": next_run, "last_run_id": last_run, "last_run": created,
            "last_state": state, "last_error": row["last_error"], "last_skipped": row["last_skipped"],
            "created": row["created"]}

    def _host_names(self) -> dict[str, str]:
        return {host["iid"]: host.get("name") or host["iid"] for host in self._service._hosts.hosts()}

    def items(self) -> list[dict[str, Any]]:
        names = self._host_names()
        return [self._public(row, names) for row in self._children(self._rows())]

    def item(self, schedule_id: str) -> dict[str, Any]:
        return self._public(self._row(schedule_id), self._host_names())

    # --- Правка ------------------------------------------------------------------------

    def _checked(self, body: Any, current: dict[str, Any] | None) -> dict[str, Any]:
        """Значения расписания после изменений окна; неверное значение - Invalid."""
        if not isinstance(body, dict):
            raise Invalid("Ожидается объект")
        unknown = set(body) - set(FIELDS)
        if unknown:
            raise Invalid(f"Поле {sorted(unknown)[0]} не поддерживается")
        if current is None:
            for name in ("task_iid", "host_iids", "kind"):
                if name not in body:
                    raise Invalid(f"Нужно поле {name}")
            values: dict[str, Any] = {"enabled": True, "run_at": 0.0, "every_min": 0, "at_min": 0,
                                      "weekdays": ALL_DAYS, "wait_min": DEFAULT_WAIT, "params": {}}
        else:
            values = {name: current[name] for name in ("task_iid", "host_iids", "params", "enabled", "kind", "run_at",
                                                        "every_min", "at_min", "weekdays", "wait_min")}
        if "task_iid" in body:
            if not isinstance(body["task_iid"], str) or not body["task_iid"]:
                raise Invalid("Нужна задача task_iid")
            values["task_iid"] = body["task_iid"]
        if "host_iids" in body:
            hosts = body["host_iids"]
            if not isinstance(hosts, list) or not all(isinstance(item, str) and item for item in hosts):
                raise Invalid("host_iids - список iid хостов")
            known = self._host_names()
            missing = [iid for iid in hosts if iid not in known]
            if missing:
                raise Invalid(f"Хост {missing[0]} не найден")
            values["host_iids"] = list(dict.fromkeys(hosts))
        if not values["host_iids"]:
            raise Invalid("Выберите хотя бы один хост")
        if "params" in body:
            params = body["params"]
            if params is None:
                params = {}
            if not isinstance(params, dict) or not all(isinstance(value, (str, int, float)) and type(value) is not bool
                                                       for value in params.values()):
                raise Invalid("Параметры должны быть объектом со строками")
            values["params"] = {str(key): str(value) for key, value in params.items()}
        if "enabled" in body:
            if not isinstance(body["enabled"], bool):
                raise Invalid("enabled - логическое значение")
            values["enabled"] = body["enabled"]
        if "kind" in body:
            if body["kind"] not in KINDS:
                raise Invalid("Вид расписания - once, interval или weekly")
            values["kind"] = body["kind"]
        if "run_at" in body:
            if not isinstance(body["run_at"], (int, float)) or isinstance(body["run_at"], bool):
                raise Invalid("Время запуска run_at - секунды от начала эпохи")
            values["run_at"] = float(body["run_at"])
        if "every_min" in body:
            values["every_min"] = _in_range(body["every_min"], EVERY_RANGE, "Интервал в минутах")
        if "at_time" in body:
            values["at_min"] = parse_time(body["at_time"])
        if "weekdays" in body:
            values["weekdays"] = days_mask(body["weekdays"])
        if "wait_min" in body:
            values["wait_min"] = _in_range(body["wait_min"], WAIT_RANGE, "Ожидание агента в минутах")
        if values["kind"] == "once":
            changed = current is None or current["kind"] != "once" or "run_at" in body or values["enabled"] \
                and not current["enabled"]
            if changed and values["run_at"] <= time.time():
                raise Invalid("Время запуска уже прошло")
        elif values["kind"] == "interval":
            _in_range(values["every_min"], EVERY_RANGE, "Интервал в минутах")
        elif (current is None or current["kind"] != "weekly") and "at_time" not in body:
            raise Invalid("Нужно время запуска at_time")
        if not values["weekdays"]:
            raise Invalid("Не выбраны дни недели")
        task = self._service.agent_task(values["task_iid"])
        if task is None:
            raise Invalid("Задача не найдена")
        compile_task(task, values["params"])
        count = len(task.get("params") or [])
        values["params"] = {f"param{number}": values["params"].get(f"param{number}", "")
                            for number in range(1, count + 1)}
        if values["task_iid"] == AGENT_UPDATE_TASK:
            values["task_iid"] = None
        return values

    @staticmethod
    def _write_children(conn, schedule_id: str, values: dict[str, Any]) -> None:
        conn.execute("DELETE FROM agent_schedule_hosts WHERE schedule_id=?", (schedule_id,))
        conn.executemany("INSERT INTO agent_schedule_hosts(schedule_id, host_iid, position) VALUES(?, ?, ?)",
                         [(schedule_id, iid, position) for position, iid in enumerate(values["host_iids"])])
        conn.execute("DELETE FROM agent_schedule_params WHERE schedule_id=?", (schedule_id,))
        conn.executemany("INSERT INTO agent_schedule_params(schedule_id, name, value) VALUES(?, ?, ?)",
                         [(schedule_id, name, value) for name, value in values["params"].items()])

    def create(self, body: Any) -> dict[str, Any]:
        values = self._checked(body, None)
        now = time.time()
        schedule_id = uuid.uuid4().hex
        with self._lock, self._db.transaction() as conn:
            conn.execute(
                "INSERT INTO agent_schedules(schedule_id, task_iid, enabled, kind, run_at, every_min, at_min, weekdays, "
                "wait_min, last_due, created) VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)",
                (schedule_id, values["task_iid"], int(values["enabled"]), values["kind"], values["run_at"],
                 values["every_min"], values["at_min"], values["weekdays"], values["wait_min"], now, now))
            self._write_children(conn, schedule_id, values)
        self._publish([schedule_id])
        return self.item(schedule_id)

    def update(self, schedule_id: str, body: Any) -> dict[str, Any]:
        with self._lock:
            current = self._row(schedule_id)
            values = self._checked(body, current)
            restart = any(values[name] != current[name] for name in _RULE) \
                or (values["enabled"] and not current["enabled"])
            with self._db.transaction() as conn:
                conn.execute(
                    "UPDATE agent_schedules SET task_iid=?, enabled=?, kind=?, run_at=?, every_min=?, at_min=?, "
                    "weekdays=?, wait_min=?, last_due=? WHERE schedule_id=?",
                    (values["task_iid"], int(values["enabled"]), values["kind"], values["run_at"], values["every_min"],
                     values["at_min"], values["weekdays"], values["wait_min"],
                     time.time() if restart else current["last_due"], schedule_id))
                self._write_children(conn, schedule_id, values)
        self._publish([schedule_id])
        return self.item(schedule_id)

    def delete(self, schedule_id: str) -> None:
        with self._lock, self._db.transaction() as conn:
            if not conn.execute("DELETE FROM agent_schedules WHERE schedule_id=?", (schedule_id,)).rowcount:
                raise NotFound("Расписание не найдено")
        self._publish([schedule_id])

    def run_now(self, schedule_id: str) -> dict[str, Any]:
        """Запустить сейчас, не меняя сроков расписания (запланированное один раз выполняется сейчас и удаляется)."""
        with self._lock:
            row = self._row(schedule_id)
            result = self._fire(row, time.time(), None)
            if row["kind"] == "once":
                self._drop(schedule_id)
            else:
                self._set(schedule_id, last_run_id=result["run_id"], last_error="",
                          last_skipped=_skipped_text(result["skipped"]))
        self._publish([schedule_id])
        return result

    def _drop(self, schedule_id: str) -> None:
        with self._db.transaction() as conn:
            conn.execute("DELETE FROM agent_schedules WHERE schedule_id=?", (schedule_id,))

    def _set(self, schedule_id: str, **values: Any) -> None:
        with self._db.transaction() as conn:
            conn.execute(f"UPDATE agent_schedules SET {', '.join(f'{name}=?' for name in values)} "
                         "WHERE schedule_id=?", (*values.values(), schedule_id))

    # --- Запуск ------------------------------------------------------------------------

    def _fire(self, row: dict[str, Any], now: float, due: float | None) -> dict[str, Any]:
        """Запуск расписания: агенты хостов в момент запуска; хосты без агента и с незавершённым заданием прежнего
        запуска пропускаются. `due` - срок (None - запуск вручную)."""
        task = self._service.agent_task(row["task_iid"])
        if task is None:
            raise Invalid("Задача не найдена")
        steps, timeout = compile_task(task, row["params"])
        if not row["host_iids"]:
            raise Invalid("В расписании не осталось хостов")
        agents = {host: agent for agent, host in self._db.query(
            "SELECT agent_id, host_iid FROM agents WHERE host_iid IS NOT NULL")}
        busy = self._jobs.busy_hosts(row["schedule_id"])
        names = self._host_names()
        agent_ids, skipped = [], []
        for host in row["host_iids"]:
            name = names.get(host, host)
            if host in busy:
                skipped.append({"agent_id": agents.get(host, ""), "host_name": name,
                                "reason": "Задание прежнего запуска расписания ещё не завершено"})
            elif host not in agents:
                skipped.append({"agent_id": "", "host_name": name, "reason": "У хоста нет агента"})
            else:
                agent_ids.append(agents[host])
        expires = (now if due is None else due) + row["wait_min"] * 60 if row["wait_min"] else 0
        return self._jobs._create(row["task_iid"], str(task.get("name") or ""), steps, timeout, agent_ids,
                                  AUTHOR if due is not None else AUTHOR_MANUAL, expires=expires,
                                  schedule_id=row["schedule_id"], skipped=skipped)

    def tick(self, now: float | None = None) -> None:
        """Сроки расписаний: наступивший запускается, пропущенный дольше `wait_min` назад - пропускается."""
        now = time.time() if now is None else now
        changed: list[str] = []
        with self._lock:
            for row in self._rows(enabled_only=True):
                schedule_id = row["schedule_id"]
                if row["last_due"] > now + CLOCK_BACK_SEC:
                    self._set(schedule_id, last_due=now)
                    changed.append(schedule_id)
                    continue
                try:
                    due = latest_due(row, row["last_due"], now)
                except Invalid:
                    continue
                if due is None:
                    continue
                changed.append(schedule_id)
                # Запланированное один раз после срока выключается (выполненное - удаляется).
                done = {"enabled": 0} if row["kind"] == "once" else {}
                if row["wait_min"] and now - due > row["wait_min"] * 60:
                    stamp = datetime.fromtimestamp(due).strftime("%d.%m %H:%M")
                    log.info("Расписание агентов %s: срок %s пропущен", schedule_id, stamp)
                    self._set(schedule_id, last_due=due, last_skipped="",
                              last_error=f"Запуск {stamp} пропущен: ядро в это время не работало", **done)
                    continue
                try:
                    result = self._fire(self._children([row])[0], now, due)
                except CoreError as exc:
                    log.info("Расписание агентов %s: запуск не создан: %s", schedule_id, exc.message)
                    self._set(schedule_id, last_due=due, last_error=exc.message, last_skipped="", **done)
                except Exception:  # noqa: BLE001 - остальные расписания продолжают
                    log.exception("Расписание агентов %s: ошибка запуска", schedule_id)
                    self._set(schedule_id, last_due=due, last_error="Внутренняя ошибка запуска (журнал ядра)",
                              last_skipped="", **done)
                else:
                    if row["kind"] == "once":
                        self._drop(schedule_id)
                    else:
                        self._set(schedule_id, last_due=due, last_run_id=result["run_id"], last_error="",
                                  last_skipped=_skipped_text(result["skipped"]))
        self._publish(changed)
