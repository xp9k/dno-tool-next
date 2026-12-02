"""Пингер: последовательный ICMP-опрос хостов системным ping, сеанс на окно.

Каждый хост опрашивается своим потоком раз в секунду (ожидание ответа 1 с, процесс
не дольше 3 с). Итоги - события (у всех `client_id`, `session_id`, `host`, `worker`):
`pinger.result` {delay, upper_bound} (delay = -1 - нет ответа), `pinger.error`
{message} - сбой запуска ping (поток завершается), `pinger.finished` - поток
завершился. Номер потока задаёт окно: результаты заменённого потока оно отбрасывает.
Сеансы клиента закрываются вместе с его потоком событий.
"""

from __future__ import annotations

import ipaddress
import os
import re
import subprocess
import sys
import threading
from core.context import CtxThread
import time
import uuid
from typing import Any, Callable

from core.errors import Invalid, NotFound

INTERVAL = 1.0
_LABEL = re.compile(r"[a-zA-Z0-9](?:[a-zA-Z0-9-]{0,61}[a-zA-Z0-9])?")
_DELAY = re.compile(r"(?:time|время)\s*([=<])\s*(\d+(?:[.,]\d+)?)\s*(?:ms|мс)", re.IGNORECASE)
_UPPER = re.compile(r"(?:time|время)\s*<", re.IGNORECASE)


def parse_ping_delay(output: str) -> float | None:
    """RTT ответа; сводка и ICMP-ошибки ответом не считаются."""
    match = _DELAY.search(output)
    if match is None:
        return None
    return float(match[2].replace(",", "."))


def valid_host(text: str) -> bool:
    """IP-адрес или имя хоста (метки DNS, не длиннее 253 символов)."""
    try:
        ipaddress.ip_address(text)
        return True
    except ValueError:
        return bool(text) and len(text) <= 253 and all(
            _LABEL.fullmatch(part) for part in text.rstrip(".").split("."))


class PingWorker:
    """Опрос одного хоста; отмена и срок процесса проверяются каждые 100 мс."""

    def __init__(self, host: str, result: Callable[[float, bool], None], error: Callable[[str], None],
                 interval: float = INTERVAL) -> None:
        self.host = host
        self.interval = interval
        self._result = result
        self._error = error
        self._stop = threading.Event()

    def stop(self) -> None:
        self._stop.set()

    def run(self) -> None:
        windows = sys.platform == "win32"
        command = (["ping", "-n", "1", "-w", "1000", self.host] if windows
                   else ["ping", "-n", "-c", "1", "-W", "1", self.host])
        environment = None if windows else {**os.environ, "LC_ALL": "C"}
        while not self._stop.is_set():
            started = time.monotonic()
            process = None
            try:
                process = subprocess.Popen(
                    command, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=environment,
                    creationflags=subprocess.CREATE_NO_WINDOW if windows else 0)
                deadline = started + 3.0
                while True:
                    try:
                        output, _ = process.communicate(timeout=0.1)
                        break
                    except subprocess.TimeoutExpired:
                        if self._stop.is_set() or time.monotonic() >= deadline:
                            process.kill()
                            output, _ = process.communicate()
                            break
                if self._stop.is_set():
                    break
                decoded = output.decode("cp866" if windows else "utf-8", errors="replace")
                delay = parse_ping_delay(decoded)
                self._result(delay if delay is not None else -1.0, bool(_UPPER.search(decoded)))
            except OSError as exc:
                self._error(str(exc))
                break
            finally:
                if process is not None:
                    if process.poll() is None:
                        process.kill()
                        process.wait()
                    for stream in (process.stdout, process.stderr):
                        if stream is not None:
                            stream.close()
            self._stop.wait(max(0.0, self.interval - (time.monotonic() - started)))


class _Session:
    def __init__(self, session_id: str, client_id: str) -> None:
        self.session_id = session_id
        self.client_id = client_id
        # Хост -> (номер потока, опрос, поток ОС)
        self.workers: dict[str, tuple[str, PingWorker, threading.Thread]] = {}


class PingerService:
    def __init__(self, publish: Callable[[str, dict], Any]) -> None:
        self._publish = publish
        self._lock = threading.Lock()
        self._sessions: dict[str, _Session] = {}

    def open(self, client_id: str) -> dict[str, Any]:
        session = _Session(uuid.uuid4().hex, client_id)
        with self._lock:
            self._sessions[session.session_id] = session
        return {"session_id": session.session_id}

    def _session(self, session_id: str, client_id: str | None) -> _Session:
        with self._lock:
            session = self._sessions.get(session_id)
        if session is None or (client_id and session.client_id != client_id):
            raise NotFound("Сеанс пингера не найден")
        return session

    def start(self, session_id: str, client_id: str | None, host: str, worker_id: str) -> dict[str, Any]:
        """Запустить опрос хоста; уже идущий опрос не перезапускается (ответ - его номер)."""
        session = self._session(session_id, client_id)
        host = host.strip()
        if not valid_host(host):
            raise Invalid(f"Некорректный адрес: {host}")
        worker_id = worker_id or uuid.uuid4().hex
        base = {"client_id": session.client_id, "session_id": session.session_id, "host": host, "worker": worker_id}

        def result(delay: float, upper_bound: bool) -> None:
            self._publish("pinger.result", {**base, "delay": delay, "upper_bound": upper_bound})

        def error(message: str) -> None:
            self._publish("pinger.error", {**base, "message": message})

        with self._lock:
            current = session.workers.get(host)
            if current is not None:
                return {"worker": current[0], "started": False}
            worker = PingWorker(host, result, error)

            def run() -> None:
                try:
                    worker.run()
                finally:
                    with self._lock:
                        if session.workers.get(host, (None,))[0] == worker_id:
                            session.workers.pop(host, None)
                    self._publish("pinger.finished", dict(base))

            thread = CtxThread(target=run, name=f"pinger-{host}", daemon=True)
            session.workers[host] = (worker_id, worker, thread)
        thread.start()
        return {"worker": worker_id, "started": True}

    def stop(self, session_id: str, client_id: str | None, host: str) -> dict[str, Any]:
        session = self._session(session_id, client_id)
        with self._lock:
            current = session.workers.pop(host.strip(), None)
        if current is not None:
            current[1].stop()
        return {"stopped": current is not None}

    def close(self, session_id: str, client_id: str | None = None) -> bool:
        with self._lock:
            session = self._sessions.get(session_id)
            if session is None or (client_id and session.client_id != client_id):
                return False
            self._sessions.pop(session_id, None)
            workers = list(session.workers.values())
            session.workers.clear()
        for _, worker, _thread in workers:
            worker.stop()
        return True

    def close_client(self, client_id: str) -> None:
        with self._lock:
            sessions = [s.session_id for s in self._sessions.values() if s.client_id == client_id]
        for session_id in sessions:
            self.close(session_id)

    def stop_all(self, timeout: float = 5.0) -> None:
        """Завершение ядра: остановить опрос и дождаться потоков (процесс ping не дольше 3 с)."""
        with self._lock:
            threads = [thread for s in self._sessions.values() for _, _, thread in s.workers.values()]
            session_ids = list(self._sessions)
        for session_id in session_ids:
            self.close(session_id)
        deadline = time.monotonic() + timeout
        for thread in threads:
            thread.join(max(0.0, deadline - time.monotonic()))
