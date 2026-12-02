"""Часть задания на хостах одной удалённой ноды (сторона оператора).

Одно задание ноды на все её хосты (`POST /api/node/execute`), события - из потока ноды
по подписке (продолжение после обрыва по номеру события). Колбэки получают
составные идентификаторы хостов, как у задания ядра. Связь потеряна дольше
`OFFLINE_LIMIT_SEC` - хосты без итога получают ошибку.
"""

from __future__ import annotations

import logging
import threading
from core.context import CtxThread
import time
from typing import Any, Callable

from protocol.hosts import node_host_ref

log = logging.getLogger(__name__)

OFFLINE_LIMIT_SEC = 120.0
COMMAND_FIELDS = ("type", "text", "background", "desktop_session")


class NodeJobRun:
    def __init__(self, client: Any, node_iid: str, task: dict[str, Any], host_iids: list[str],
                 params: dict[str, str], timeout: Any, *, started: Callable[[str], None],
                 progress: Callable[[str, str], None], input_wait: Callable[[str, bool], None],
                 result: Callable[[str, bool, str], None]) -> None:
        self._client = client
        self._node = node_iid
        self._task = task
        self._hosts = list(dict.fromkeys(host_iids))
        self._params = params
        self._timeout = timeout
        self._started, self._progress, self._input_wait, self._result = started, progress, input_wait, result
        self._done = threading.Event()
        self._finished: set[str] = set()
        self._lock = threading.Lock()
        self._aborted = False
        self.job_id = ""
        self._thread = CtxThread(target=self._run, name=f"node-job-{node_iid[:8]}", daemon=True)

    def start(self) -> None:
        self._thread.start()

    def wait(self, timeout: float | None = None) -> None:
        self._thread.join(timeout)

    def _ref(self, host_iid: str) -> str:
        return node_host_ref(self._node, host_iid)

    def _finish(self, host_iid: str, success: bool, output: str) -> None:
        with self._lock:
            if host_iid in self._finished or host_iid not in self._hosts:
                return
            self._finished.add(host_iid)
            complete = len(self._finished) == len(self._hosts)
        self._result(self._ref(host_iid), success, output)
        if complete:
            self._done.set()

    def _finish_rest(self, text: str) -> None:
        for host_iid in self._hosts:
            self._finish(host_iid, False, text)
        self._done.set()

    def _run(self) -> None:
        client = self._client
        if client is None or not client.online:
            self._finish_rest("Нода недоступна")
            return
        commands = [{key: cmd[key] for key in COMMAND_FIELDS if key in cmd}
                    for cmd in self._task.get("commands", []) if isinstance(cmd, dict)]
        payload: dict[str, Any] = {"commands": commands, "device_iids": self._hosts, "params": self._params,
                                   "session": bool(self._task.get("session", False)),
                                   "desktop_session": bool(self._task.get("desktop_session", False))}
        try:
            timeout = int(self._timeout)
            if 1 <= timeout <= 86400:
                payload["timeout"] = timeout
        except (TypeError, ValueError):
            pass
        try:
            response = client.request("POST", "/api/node/execute", payload)
        except Exception as error:  # noqa: BLE001 - итог хостов с причиной
            self._finish_rest(f"Нода недоступна: {error}")
            return
        if response.status_code != 200:
            detail = ""
            if response.headers.get("content-type", "").startswith("application/json"):
                detail = str((response.json() or {}).get("detail") or "")
            self._finish_rest(f"Нода отказала в запуске: {detail or f'HTTP {response.status_code}'}")
            return
        self.job_id = str(response.json().get("job_id") or "")
        client.follow_job(self.job_id, self._event)
        if self._aborted:
            self.abort()
        offline_since: float | None = None
        while not self._done.wait(1.0):
            if client.online:
                offline_since = None
                continue
            offline_since = offline_since or time.monotonic()
            if time.monotonic() - offline_since > OFFLINE_LIMIT_SEC:
                client.forget_job(self.job_id)
                self._finish_rest("Связь с нодой потеряна")

    def _event(self, data: dict[str, Any]) -> None:
        kind, host_iid = data.get("type"), str(data.get("device_iid") or "")
        if kind == "device_start" and host_iid:
            self._started(self._ref(host_iid))
        elif kind == "progress" and host_iid:
            self._progress(self._ref(host_iid), str(data.get("chunk") or ""))
        elif kind == "input_wait" and host_iid:
            self._input_wait(self._ref(host_iid), bool(data.get("waiting")))
        elif kind == "device_result" and host_iid:
            self._finish(host_iid, bool(data.get("success")), str(data.get("output") or ""))
        elif kind == "aborted":
            self._finish_rest("Прервано пользователем")
        elif kind == "error":
            self._finish_rest(str(data.get("message") or "Ошибка задания на ноде"))
        elif kind == "finished":
            self._finish_rest("Нода не прислала итог хоста")

    def abort(self) -> None:
        self._aborted = True
        if self.job_id and self._client is not None:
            try:
                self._client.request("POST", f"/api/node/execute/{self.job_id}/abort", timeout=10)
            except Exception:  # noqa: BLE001 - нода недоступна: итог придёт по сроку
                log.debug("Нода %s: отмена задания не отправлена", self._node, exc_info=True)

    def send_input(self, host_iid: str, text: str) -> bool:
        if not self.job_id or self._client is None:
            return False
        try:
            response = self._client.request("POST", f"/api/node/execute/{self.job_id}/input",
                                            {"device_iid": host_iid, "text": text}, timeout=10)
            return response.status_code == 200 and bool(response.json().get("ok"))
        except Exception:  # noqa: BLE001
            return False
