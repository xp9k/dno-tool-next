"""Задания веб-интерфейса: запуск задачи на хостах, буфер событий и повтор после обновления страницы.

Задание живёт отдельно от WebSocket: обновление страницы его не прерывает, события
копятся в буфере, новый просмотр получает пропущенные (seq больше последнего
полученного) и дальше живые. Задания разных пользователей идут параллельно в одном
пуле на `execution.thread_count` потоков; каждый видит только свои задания.

События (`type`): start, device_start, progress {chunk}, device_result {success,
output}, finished {summary}, aborted, error {message}. Выполняет `CommandRun` ядра.
"""

from __future__ import annotations

import asyncio
import itertools
import json
import logging
import threading
from core.context import CtxThread
import time
import uuid
from collections import deque
from dataclasses import dataclass, field
from typing import Any, Callable

from core.commands.device import Device
from core.commands.model import Command
from core.commands.orchestrator import CommandEvents, CommandRun
from core.services.pools import TrackedThreadPoolExecutor

log = logging.getLogger(__name__)

# Предел числа событий в буфере задания; при переполнении старые вытесняются.
JOB_EVENT_BUFFER_MAX = 10000
# Предел объёма живого вывода в буфере (символы).
JOB_PROGRESS_BUFFER_CHARS = 64 * 1024 * 1024
# Итоги хостов живут до конца срока задания: сверх бюджета хранится только конец.
JOB_FINAL_OUTPUT_BUDGET_CHARS = 512 * 1024 * 1024
JOB_OVER_BUDGET_TAIL_CHARS = 64 * 1024
FINISHED_STATES = ("finished", "aborted", "error")


@dataclass
class JobEvent:
    seq: int
    type: str
    device_iid: str | None = None
    payload: dict[str, Any] = field(default_factory=dict)

    def to_dict(self) -> dict[str, Any]:
        out: dict[str, Any] = {"seq": self.seq, "type": self.type}
        if self.device_iid is not None:
            out["device_iid"] = self.device_iid
        out.update(self.payload)
        return out


@dataclass
class Job:
    id: str
    owner: str
    task_iid: str
    task_name: str
    device_iids: list[str]
    created_at: float
    status: str = "pending"  # pending | running | finished | aborted | error
    finished_at: float | None = None
    summary: dict[str, Any] | None = None
    events: deque = field(default_factory=lambda: deque(maxlen=JOB_EVENT_BUFFER_MAX))
    event_seq: int = 0
    subscribers: set = field(default_factory=set)
    run: CommandRun | None = None
    thread: threading.Thread | None = None
    truncated: bool = False
    final_results: dict[str, dict[str, Any]] = field(default_factory=dict)
    _lock: Any = field(default_factory=threading.RLock, repr=False, compare=False)
    _first_start: dict[str, JobEvent] = field(default_factory=dict, repr=False)
    _result_seq: dict[str, int] = field(default_factory=dict, repr=False)
    _progress_chars: int = 0
    _final_chars: int = 0

    def append_event(self, evt_type: str, device_iid: str | None = None, **payload: Any) -> JobEvent:
        with self._lock:
            self.event_seq += 1
            payload.setdefault("job_id", self.id)
            if evt_type == "device_result" and device_iid is not None:
                self._apply_final_budget(device_iid, payload)
            evt = JobEvent(self.event_seq, evt_type, device_iid, payload)
            if len(self.events) == self.events.maxlen:
                self._progress_chars -= self._progress_size(self.events[0])
                self.truncated = True
            self.events.append(evt)
            if evt_type == "progress":
                self._progress_chars += self._progress_size(evt)
                while self._progress_chars > JOB_PROGRESS_BUFFER_CHARS and len(self.events) > 1:
                    self._progress_chars -= self._progress_size(self.events.popleft())
                    self.truncated = True
            elif evt_type == "device_start" and device_iid is not None:
                self._first_start.setdefault(device_iid, evt)
            elif evt_type == "device_result" and device_iid is not None:
                # Итоги хранятся отдельно от вытесняемого журнала вывода.
                self.final_results[device_iid] = evt.to_dict()
                self._result_seq[device_iid] = evt.seq
            return evt

    @staticmethod
    def _progress_size(evt: JobEvent) -> int:
        return len(evt.payload.get("chunk") or "") if evt.type == "progress" else 0

    def _apply_final_budget(self, device_iid: str, payload: dict[str, Any]) -> None:
        previous = self.final_results.get(device_iid)
        if previous is not None:
            self._final_chars -= len(previous.get("output") or "")
        output = payload.get("output")
        if not isinstance(output, str):
            return
        if self._final_chars + len(output) > JOB_FINAL_OUTPUT_BUDGET_CHARS and len(output) > JOB_OVER_BUDGET_TAIL_CHARS:
            skipped = len(output) - JOB_OVER_BUDGET_TAIL_CHARS
            output = (f"[… пропущено {skipped} символов: исчерпан бюджет памяти задания …]\n"
                      + output[-JOB_OVER_BUDGET_TAIL_CHARS:])
            payload["output"] = output
        self._final_chars += len(output)

    def host_last_state(self, device_iid: str) -> dict[str, Any] | None:
        """Итог хоста, иначе начало выполнения: для снимка состояния при переподключении."""
        with self._lock:
            if device_iid in self.final_results:
                return dict(self.final_results[device_iid])
            start = self._first_start.get(device_iid)
            return start.to_dict() if start is not None else None

    def progress(self) -> dict[str, int]:
        with self._lock:
            return {"done": len(self.final_results), "total": len(self.device_iids)}

    def describe(self) -> dict[str, Any]:
        with self._lock:
            out = {"id": self.id, "task_iid": self.task_iid, "task_name": self.task_name,
                   "device_iids": list(self.device_iids), "status": self.status, "created_at": self.created_at,
                   "latest_seq": self.event_seq, "truncated": self.truncated,
                   "progress": {"done": len(self.final_results), "total": len(self.device_iids)}}
            if self.status in FINISHED_STATES:
                out["finished_at"] = self.finished_at
                out["summary"] = self.summary
            return out


class WebJobManager:
    """Реестр заданий веб-интерфейса со сроком хранения завершённых."""

    def __init__(self, command_threads: Callable[[], int], ttl_minutes: Callable[[], int]) -> None:
        self._jobs: dict[str, Job] = {}
        self._lock = threading.RLock()
        self._command_threads = command_threads
        self._ttl_minutes = ttl_minutes
        self._loop: asyncio.AbstractEventLoop | None = None
        self._pool: TrackedThreadPoolExecutor | None = None
        self._pool_size = 0
        self._closed = False

    def set_loop(self, loop: asyncio.AbstractEventLoop) -> None:
        self._loop = loop

    def _executor(self) -> TrackedThreadPoolExecutor:
        size = max(1, int(self._command_threads() or 1))
        with self._lock:
            if self._pool is None or self._pool_size != size:
                old = self._pool
                self._pool = TrackedThreadPoolExecutor(max_workers=size, thread_name_prefix="web-command",
                                                       label="Команды веб-сервера", source="web")
                self._pool_size = size
                if old is not None:
                    old.shutdown(wait=False)  # начатые задачи доработают
            return self._pool

    def submit_command(self, fn: Callable[..., Any], *args: Any, metadata: dict[str, Any]) -> Any:
        """Разовая операция на хосте (питание, выход) в пуле команд веб-сервера."""
        if self._closed:
            raise RuntimeError("Веб-сервер остановлен")
        return self._executor().submit(fn, *args, metadata=metadata)

    # --- Срок хранения ------------------------------------------------------

    def cleanup_expired(self) -> int:
        ttl = max(0, int(self._ttl_minutes() or 0)) * 60
        if ttl <= 0:
            return 0
        now = time.time()
        with self._lock:
            stale = [jid for jid, job in self._jobs.items()
                     if job.status in FINISHED_STATES and job.finished_at is not None
                     and (job.thread is None or not job.thread.is_alive()) and now - job.finished_at > ttl]
            for jid in stale:
                del self._jobs[jid]
        return len(stale)

    # --- Запуск ---------------------------------------------------------------

    def start(self, owner: str, task: dict[str, Any], hosts: list[dict[str, Any]], params: dict[str, str],
              timeout: float, on_done: Callable[[], None] | None = None) -> Job:
        """Создать задание и начать выполнение; события уходят подписчикам по мере готовности."""
        if self._closed:
            raise RuntimeError("Веб-сервер остановлен")
        self.cleanup_expired()
        devices = [Device.from_host(host) for host in hosts]
        job = Job(id=uuid.uuid4().hex, owner=owner, task_iid=str(task.get("iid") or ""),
                  task_name=str(task.get("name") or ""), device_iids=[d.iid for d in devices],
                  created_at=time.time())
        commands = [Command(cmd) for cmd in task.get("commands", [])]

        def device_started(device: Device) -> None:
            self._emit(job, "device_start", device.iid)

        def progress(device: Device, text: str) -> None:
            if text:
                self._emit(job, "progress", device.iid, chunk=text)

        def input_wait(device: Device, waiting: bool) -> None:
            self._emit(job, "input_wait", device.iid, waiting=bool(waiting))

        def command_started(device: Device, command: Command) -> None:
            # Текст шага до подстановки параметров: пароли связок в браузер не уходят.
            self._emit(job, "command_start", device.iid, command_type=str(command.commandType),
                       command=command.text)

        results: dict[str, bool] = {}

        def result(device: Device, success: bool, output: str) -> None:
            with job._lock:
                if device.iid in results:
                    return
                results[device.iid] = bool(success)
            self._emit(job, "device_result", device.iid, success=bool(success), output=output or "")

        run = CommandRun(devices, commands, timeout,
                         CommandEvents(device_started=device_started, progress=progress,
                                       input_wait_changed=input_wait, result=result,
                                       command_started=command_started),
                         params=params, session=bool(task.get("session", False)),
                         desktop_session=task.get("desktop_session", False), executor=self._executor(),
                         web_output=True)
        job.run = run
        with self._lock:
            self._jobs[job.id] = job
        self._emit(job, "start", task_iid=job.task_iid, task_name=job.task_name, device_iids=list(job.device_iids),
                   device_hosts=[d.host for d in devices], timeout=timeout)

        def worker() -> None:
            try:
                with self._lock:
                    # Отмена до старта потока уже поставила «aborted»: не затирать.
                    if job.status == "pending":
                        job.status = "running"
                run.execute()
            except Exception as error:  # noqa: BLE001 - итог задания с текстом ошибки
                log.exception("Веб-задание %s: сбой", job.id)
                with self._lock:
                    if job.status not in FINISHED_STATES:
                        job.status = "error"
                        job.finished_at = time.time()
                        self._emit(job, "error", message=f"Ошибка выполнения: {error}")
            finally:
                success = sum(1 for ok in results.values() if ok)
                summary = {"success": success, "error": len(job.device_iids) - success, "total": len(job.device_iids)}
                self._finalize(job, summary)
                if on_done is not None:
                    try:
                        on_done()
                    except Exception:  # noqa: BLE001
                        log.exception("Веб-задание %s: ошибка очистки", job.id)

        job.thread = CtxThread(target=worker, name=f"web-job-{job.id[:8]}", daemon=True)
        job.thread.start()
        log.info("Веб-задание %s «%s» (%s): %s хостов", job.id, job.task_name, owner, len(devices))
        return job

    def _finalize(self, job: Job, summary: dict[str, Any]) -> None:
        with self._lock:
            if job.status in FINISHED_STATES:
                # Отменённое задание уже отправило «aborted»; ошибка - «error».
                if job.status == "error":
                    job.summary = summary
                return
            job.status = "finished"
            job.finished_at = time.time()
            job.summary = summary
        self._emit(job, "finished", summary=summary)

    def abort(self, job_id: str) -> bool:
        """Отменить: исполнитель прерывается, «aborted» уходит сразу, не дожидаясь хостов."""
        job = self.get(job_id)
        if job is None:
            return False
        if job.run is not None:
            try:
                job.run.abort()
            except Exception:  # noqa: BLE001
                log.warning("Веб-задание %s: ошибка отмены", job_id, exc_info=True)
        with self._lock:
            if job.status in FINISHED_STATES:
                return True
            job.status = "aborted"
            job.finished_at = time.time()
        self._emit(job, "aborted")
        return True

    def send_input(self, job_id: str, iid: str, text: str) -> bool:
        job = self.get(job_id)
        return bool(job is not None and job.run is not None and job.run.send_input(iid, text))

    def shutdown(self) -> None:
        self._closed = True
        with self._lock:
            jobs = list(self._jobs.values())
        for job in jobs:
            if job.status in ("pending", "running"):
                self.abort(job.id)
        with self._lock:
            pool, self._pool = self._pool, None
        if pool is not None:
            pool.shutdown(wait=False, cancel_futures=True)

    # --- Чтение ----------------------------------------------------------------

    def get(self, job_id: str) -> Job | None:
        with self._lock:
            return self._jobs.get(job_id)

    def list_active(self, owner: str) -> list[Job]:
        with self._lock:
            return [j for j in self._jobs.values() if j.owner == owner and j.status in ("pending", "running")]

    def list_finished(self, owner: str) -> list[Job]:
        self.cleanup_expired()
        with self._lock:
            out = [j for j in self._jobs.values()
                   if j.owner == owner and j.status in FINISHED_STATES and j.finished_at is not None]
        out.sort(key=lambda j: -(j.finished_at or 0))
        return out

    def events_since(self, job_id: str, last_seq: int, *, compact: bool = False) -> dict[str, Any] | None:
        """События с seq > last_seq и последнее состояние каждого хоста.

        compact - для частого опроса: в host_states только итоги, вытесненные из
        журнала и ещё не полученные клиентом.
        """
        job = self.get(job_id)
        if job is None:
            return None
        with job._lock:
            missing = max(0, job.event_seq - last_seq)
            tail = list(itertools.islice(reversed(job.events), missing))
            tail.reverse()
            events = [e.to_dict() for e in tail]
            if compact:
                first_seq = job.events[0].seq if job.events else job.event_seq + 1
                host_states = {iid: dict(job.final_results[iid]) for iid, seq in job._result_seq.items()
                               if last_seq < seq < first_seq}
            else:
                host_states = {}
                for iid in job.device_iids:
                    state = job.host_last_state(iid)
                    if state is not None:
                        host_states[iid] = state
            return {"events": events, "truncated": job.truncated, "latest_seq": job.event_seq,
                    "status": job.status, "summary": job.summary, "host_states": host_states}

    def encode_events(self, job_id: str, last_seq: int, *, compact: bool = False) -> bytes | None:
        """Ответ опроса в байтах; вызывается вне цикла событий (большой вывод)."""
        data = self.events_since(job_id, last_seq, compact=compact)
        if data is None:
            return None

        def encode(value: Any) -> bytes:
            return json.dumps(value, ensure_ascii=False, separators=(",", ":"), default=str).encode("utf-8")

        events = b",".join(encode(event) for event in data["events"])
        states = b",".join(encode(iid) + b":" + encode(state) for iid, state in data["host_states"].items())
        rest = {key: value for key, value in data.items() if key not in ("events", "host_states")}
        return b"".join((b'{"events":[', events, b'],"host_states":{', states, b"},", encode(rest)[1:]))

    # --- Подписчики ------------------------------------------------------------

    def _emit(self, job: Job, evt_type: str, device_iid: str | None = None, **payload: Any) -> JobEvent:
        # Запись и отправка под одной блокировкой: подписчики получают события по порядку seq.
        with job._lock:
            evt = job.append_event(evt_type, device_iid, **payload)
            self._dispatch(job, evt)
        return evt

    def _dispatch(self, job: Job, evt: JobEvent) -> None:
        loop = self._loop
        if loop is None:
            return
        with job._lock:
            queues = list(job.subscribers)
        if not queues:
            return

        def put() -> None:
            for queue in queues:
                try:
                    queue.put_nowait(evt)
                except asyncio.QueueFull:
                    log.warning("Веб-задание %s: подписчик отстаёт, событие пропущено", job.id)

        try:
            loop.call_soon_threadsafe(put)
        except RuntimeError:
            pass  # цикл сервера уже остановлен

    def subscribe(self, job_id: str, maxsize: int = 10000) -> asyncio.Queue | None:
        """Очередь живых событий задания; вызывается в цикле событий сервера."""
        job = self.get(job_id)
        if job is None:
            return None
        queue: asyncio.Queue = asyncio.Queue(maxsize=maxsize)
        with job._lock:
            job.subscribers.add(queue)
        return queue

    def unsubscribe(self, job_id: str, queue: asyncio.Queue) -> None:
        job = self.get(job_id)
        if job is not None:
            with job._lock:
                job.subscribers.discard(queue)
