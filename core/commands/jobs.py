"""Задания: запуск задачи на хостах, живой вывод, ввод, отмена, итоги.

Одновременно выполняется одно задание («Задача уже запущена»).
События хаба:
- `job.started` {job_id, name, hosts: [iid]};
- `job.host` {job_id, iid, state: "executing" | "input_wait"} - начало на хосте и
  переходы ожидания ввода (`set_executing`, `set_input_wait_changed`);
- `job.output` {job_id, chunks: {iid: текст}} - живой вывод пачками раз в 100 мс,
  событие без номера (не хранится для досылки: после переподключения клиент
  берёт состояние из GET /jobs/current, итог хоста приходит отдельно);
- `job.result` {job_id, iid, success, output, truncated, size} - итог хоста; вывод
  длиннее `RESULT_EVENT_MAX_CHARS` урезан (начало и конец), полный текст -
  GET /jobs/{job_id}/output/{iid};
- `job.finished` {job_id, cancelled}.

Перед событием состояния и итогом хоста отправляется накопленный вывод этого
хоста: приглашение должно появиться раньше статуса ожидания ввода.
"""

from __future__ import annotations

import logging
import threading
from core.context import CtxThread
import time
import uuid
from dataclasses import dataclass, field
from typing import Any

from core.commands.device import Device
from core.commands.env import config
from core.commands.model import Command
from core.commands.orchestrator import CommandEvents, CommandRun
from core.commands.schema import task_error
from core.errors import Busy, Invalid, NotFound
from protocol.hosts import split_host_ref

log = logging.getLogger(__name__)

RESULT_EVENT_MAX_CHARS = 64 * 1024
OUTPUT_BATCH_SEC = 0.1
BUSY_MESSAGE = "Задача уже запущена. Отмените ее, чтобы запустить новую."


class JobEvents:
    STARTED = "job.started"
    HOST = "job.host"
    OUTPUT = "job.output"
    RESULT = "job.result"
    FINISHED = "job.finished"


@dataclass
class _HostState:
    iid: str
    name: str
    device: Device | None
    state: str = "pending"  # pending | executing | input_wait | done
    success: bool | None = None
    output: str = ""
    started_at: float | None = None
    finished_at: float | None = None
    # Хост удалённой ноды (iid - составной «<хост>@<нода>»).
    node: str | None = None


@dataclass
class Job:
    job_id: str
    name: str
    hosts: list[_HostState]
    started_at: float = field(default_factory=time.time)
    running: bool = True
    cancelled: bool = False
    run: CommandRun | None = None
    node_runs: dict[str, Any] = field(default_factory=dict)

    def host(self, iid: str) -> _HostState | None:
        for item in self.hosts:
            if item.iid == iid:
                return item
        return None


def _bounded_event_text(text: str) -> tuple[str, bool]:
    if len(text) <= RESULT_EVENT_MAX_CHARS:
        return text, False
    half = RESULT_EVENT_MAX_CHARS // 2
    return text[:half] + "\n" + text[-half:], True


class _OutputBatcher:
    """Склейка живого вывода хостов в одно событие за интервал."""

    def __init__(self, hub: Any, job_id: str) -> None:
        self._hub = hub
        self._job_id = job_id
        self._lock = threading.Lock()
        self._pending: dict[str, list[str]] = {}
        self._stop = threading.Event()
        self._thread = CtxThread(target=self._loop, name="job-output", daemon=True)
        self._thread.start()

    def push(self, iid: str, text: str) -> None:
        if not text:
            return
        with self._lock:
            self._pending.setdefault(iid, []).append(text)

    def publish_after_flush(self, iid: str, event_type: str, data: dict[str, Any]) -> None:
        """Отправить вывод хоста, затем событие, под одной блокировкой (порядок)."""
        with self._lock:
            pending = self._pending.pop(iid, None)
            if pending:
                self._hub.publish_volatile(
                    JobEvents.OUTPUT, {"job_id": self._job_id, "chunks": {iid: "".join(pending)}}
                )
            self._hub.publish(event_type, data)

    def flush(self) -> None:
        with self._lock:
            if not self._pending:
                return
            chunks = {iid: "".join(parts) for iid, parts in self._pending.items()}
            self._pending.clear()
            self._hub.publish_volatile(JobEvents.OUTPUT, {"job_id": self._job_id, "chunks": chunks})

    def _loop(self) -> None:
        while not self._stop.wait(OUTPUT_BATCH_SEC):
            self.flush()

    def close(self) -> None:
        self._stop.set()
        self._thread.join(timeout=2)
        self.flush()


class JobService:
    def __init__(self, hub: Any, host_store: Any, node_clients: Any = None) -> None:
        self._hub = hub
        self._hosts = host_store
        # Хосты удалённых нод выполняются заданием на их ноде (`core.nodes.jobs`).
        self._node_clients = node_clients
        self._lock = threading.Lock()
        self._job: Job | None = None
        self._thread: threading.Thread | None = None
        self.client_id = ""

    # --- Запуск ---------------------------------------------------------------

    def start(
        self,
        task: dict[str, Any],
        host_iids: list[str],
        params: dict[str, Any] | None = None,
        job_id: str | None = None,
        client_id: str = "",
        owner: Any = None,
    ) -> str:
        if not isinstance(task, dict):
            raise Invalid("Задача должна быть объектом")
        error = task_error(task)
        if error:
            raise Invalid(error)
        if not host_iids:
            raise Invalid("Нет хостов для выполнения задачи")
        if params is not None and not isinstance(params, dict):
            raise Invalid("Параметры должны быть объектом")
        if job_id is not None and (not isinstance(job_id, str) or not job_id.strip() or len(job_id) > 64):
            raise Invalid("Неверный идентификатор задания")

        hosts: list[_HostState] = []
        seen: set[str] = set()
        for iid in host_iids:
            if iid in seen:
                continue
            seen.add(iid)
            node, host_iid = split_host_ref(iid)
            if node:
                client = self._node_clients.client(node) if self._node_clients is not None else None
                remote = client.find_host(host_iid) if client is not None else None
                hosts.append(_HostState(iid=iid, name=str((remote or {}).get("name") or host_iid), device=None,
                                        node=node))
                continue
            try:
                data = self._hosts.get(iid)
            except NotFound:
                hosts.append(_HostState(iid=iid, name=iid, device=None))
                continue
            device = Device.from_host(data)
            hosts.append(_HostState(iid=iid, name=device.name, device=device))

        timeout = task.get("timeout", config.app.ssh.command_timeout)
        commands = [Command(cmd) for cmd in task.get("commands", [])]
        # Значения параметров - строки, как из окна ввода параметров.
        clean_params = {str(k): "" if v is None else str(v) for k, v in (params or {}).items()}

        with self._lock:
            if self._job is not None and self._job.running:
                raise Busy(BUSY_MESSAGE)
            job = Job(job_id=job_id or uuid.uuid4().hex, name=str(task.get("name") or ""), hosts=hosts)
            # Клиент задания: ему передаются локальные команды службы (local_delegate).
            self.client_id = client_id
            batcher = _OutputBatcher(self._hub, job.job_id)
            devices = [h.device for h in hosts if h.device is not None]

            def on_started(iid: str) -> None:
                state = job.host(iid)
                if state is None or state.state == "done":
                    return
                state.state = "executing"
                if state.started_at is None:
                    state.started_at = time.time()
                batcher.publish_after_flush(iid, JobEvents.HOST, {"job_id": job.job_id, "iid": iid, "state": "executing"})

            def on_progress(iid: str, text: str) -> None:
                state = job.host(iid)
                if state is None or state.state == "done":
                    return
                if state.started_at is None:
                    state.started_at = time.time()
                batcher.push(iid, text)

            def on_input_wait(iid: str, waiting: bool) -> None:
                state = job.host(iid)
                if state is None or state.state == "done":
                    return
                state.state = "input_wait" if waiting else "executing"
                batcher.publish_after_flush(iid, JobEvents.HOST, {"job_id": job.job_id, "iid": iid, "state": state.state})

            def on_result(iid: str, success: bool, output: str) -> None:
                state = job.host(iid)
                if state is None or state.state == "done":
                    return
                state.state = "done"
                state.success = bool(success)
                state.output = output or ""
                state.finished_at = time.time()
                text, truncated = _bounded_event_text(state.output)
                batcher.publish_after_flush(iid, JobEvents.RESULT, {
                    "job_id": job.job_id, "iid": iid, "success": state.success, "output": text,
                    "truncated": truncated, "size": len(state.output)})

            def device_started(device: Device) -> None:
                on_started(device.iid)

            def progress(device: Device, text: str) -> None:
                on_progress(device.iid, text)

            def input_wait(device: Device, waiting: bool) -> None:
                on_input_wait(device.iid, waiting)

            def result(device: Device, success: bool, output: str) -> None:
                on_result(device.iid, success, output)

            events = CommandEvents(
                device_started=device_started, progress=progress, input_wait_changed=input_wait, result=result
            )
            run = CommandRun(
                devices,
                commands,
                timeout,
                events,
                params=clean_params,
                session=bool(task.get("session", False)),
                desktop_session=task.get("desktop_session", False),
            )
            run.owner = owner
            job.run = run
            from core.nodes.jobs import NodeJobRun

            by_node: dict[str, list[str]] = {}
            for state in hosts:
                if state.node:
                    by_node.setdefault(state.node, []).append(split_host_ref(state.iid)[1])
            for node, host_iids in by_node.items():
                client = self._node_clients.client(node) if self._node_clients is not None else None
                job.node_runs[node] = NodeJobRun(client, node, task, host_iids, clean_params, timeout,
                                                 started=on_started, progress=on_progress,
                                                 input_wait=on_input_wait, result=on_result)
            self._job = job
            self._hub.publish(
                JobEvents.STARTED,
                {"job_id": job.job_id, "name": job.name, "hosts": [h.iid for h in hosts]},
            )
            # Хосты, которых уже нет в дереве, получают итог сразу.
            for state in hosts:
                if state.device is None and not state.node:
                    state.state = "done"
                    state.success = False
                    state.output = "Хост не найден"
                    state.finished_at = time.time()
                    self._hub.publish(
                        JobEvents.RESULT,
                        {
                            "job_id": job.job_id,
                            "iid": state.iid,
                            "success": False,
                            "output": state.output,
                            "truncated": False,
                            "size": len(state.output),
                        },
                    )

            def worker() -> None:
                try:
                    for node_run in job.node_runs.values():
                        node_run.start()
                    if devices:
                        run.execute()
                    for node_run in job.node_runs.values():
                        node_run.wait()
                except Exception:  # noqa: BLE001
                    log.exception("Ошибка выполнения задания %s", job.job_id)
                finally:
                    batcher.close()
                    with self._lock:
                        job.running = False
                    self._hub.publish(
                        JobEvents.FINISHED, {"job_id": job.job_id, "cancelled": job.cancelled}
                    )

            self._thread = CtxThread(target=worker, name=f"job-{job.job_id[:8]}", daemon=True)
            self._thread.start()
        log.info("Задание %s «%s»: %s хостов", job.job_id, job.name, len(hosts))
        return job.job_id

    # --- Управление -----------------------------------------------------------

    def _get(self, job_id: str) -> Job:
        with self._lock:
            job = self._job
        if job is None or job.job_id != job_id:
            raise NotFound(f"Задание {job_id} не найдено")
        return job

    def cancel(self, job_id: str) -> bool:
        job = self._get(job_id)
        if not job.running or job.run is None:
            return False
        job.cancelled = True
        job.run.abort()
        for node_run in job.node_runs.values():
            node_run.abort()
        return True

    def send_input(self, job_id: str, iid: str, text: str) -> bool:
        job = self._get(job_id)
        if not job.running or job.run is None:
            return False
        node, host_iid = split_host_ref(iid)
        if node:
            node_run = job.node_runs.get(node)
            return node_run.send_input(host_iid, text) if node_run is not None else False
        return job.run.send_input(iid, text)

    def output(self, job_id: str, iid: str) -> str:
        job = self._get(job_id)
        state = job.host(iid)
        if state is None:
            raise NotFound(f"Хост {iid} не входит в задание")
        return state.output

    def current(self) -> dict[str, Any] | None:
        with self._lock:
            job = self._job
        if job is None:
            return None
        return {
            "job_id": job.job_id,
            "name": job.name,
            "running": job.running,
            "cancelled": job.cancelled,
            "started_at": job.started_at,
            "hosts": [
                {
                    "iid": h.iid,
                    "state": h.state,
                    "success": h.success,
                    "output": _bounded_event_text(h.output)[0],
                    "truncated": len(h.output) > RESULT_EVENT_MAX_CHARS,
                    "started_at": h.started_at,
                    "finished_at": h.finished_at,
                }
                for h in job.hosts
            ],
        }

    def is_running(self) -> bool:
        with self._lock:
            return self._job is not None and self._job.running

    def stop(self, timeout: float = 5.0) -> None:
        """Завершение ядра: отменить задание и подождать его поток."""
        with self._lock:
            job, thread = self._job, self._thread
        if job is not None and job.running and job.run is not None:
            job.cancelled = True
            job.run.abort()
            for node_run in job.node_runs.values():
                node_run.abort()
        if thread is not None:
            thread.join(timeout)
