"""Терминал браузера: интерактивная оболочка хоста в WebSocket.

Соединение, PTY и чтение вывода - в потоке пула; WebSocket только пересылает байты.
Ограничение очереди к браузеру притормаживает удалённую команду, а не весь сервер.
Пула из ядра (SSH и правила хостов) достаточно: ключи, known_hosts и учётные данные те же.
"""

from __future__ import annotations

import asyncio
import logging
import threading
from typing import Any, Callable

import paramiko

from core.commands.device import Device
from core.commands.sftp_files import OperationControl, describe_ssh_failure
from core.services.pools import TrackedThreadPoolExecutor

log = logging.getLogger(__name__)

MAX_SESSIONS = 8
MAX_DIMENSION = 500
READ_SIZE = 32768
OUTPUT_QUEUE_SIZE = 64
CONNECT_DEADLINE_SEC = 30


class TerminalSession:
    """Канал одного окна: вывод читает поток пула, ввод пишет WebSocket-поток."""

    def __init__(self, device: Device, loop: asyncio.AbstractEventLoop, output: asyncio.Queue,
                 cols: int, rows: int) -> None:
        self.device = device
        self._loop = loop
        self._output = output
        self._cols, self._rows = cols, rows
        self._slots = threading.BoundedSemaphore(OUTPUT_QUEUE_SIZE)
        self._stop = threading.Event()
        self._lock = threading.Lock()
        self._client: paramiko.SSHClient | None = None
        self._channel: paramiko.Channel | None = None
        self._ready = threading.Event()
        self.error = ""

    def released(self) -> None:
        try:
            self._slots.release()
        except ValueError:
            pass

    def _post(self, item: bytes | None) -> bool:
        if item is not None:
            while not self._slots.acquire(timeout=0.25):
                if self._stop.is_set():
                    return False
        try:
            self._loop.call_soon_threadsafe(self._output.put_nowait, item)
        except RuntimeError:
            return False
        return True

    def run(self) -> None:
        from core.commands.executor_base import create_ssh_client

        client = paramiko.SSHClient()
        with self._lock:
            self._client = client
        try:
            if self._stop.is_set():
                return
            create_ssh_client(self.device, client=client)
            transport = client.get_transport()
            if transport is None:
                raise ConnectionError("Нет SSH-соединения")
            control = OperationControl(self._stop.is_set)
            channel = transport.open_session(timeout=10)
            with self._lock:
                self._channel = channel
            channel.settimeout(0.5)
            with control.watch(channel):
                channel.get_pty(term="xterm-256color", width=self._cols, height=self._rows)
                channel.invoke_shell()
            self._ready.set()
            while not self._stop.is_set():
                try:
                    data = channel.recv(READ_SIZE)
                except TimeoutError:
                    continue
                if not data or not self._post(data):
                    break
        except Exception as error:  # noqa: BLE001 - причина уходит в окно
            if not self._stop.is_set():
                self.error = describe_ssh_failure(error)
                log.info("Веб-терминал %s: %s", self.device.host, type(error).__name__)
        finally:
            self.close()
            self._post(None)

    def send(self, data: bytes) -> None:
        self._ready.wait(CONNECT_DEADLINE_SEC)
        channel = self._channel
        if channel is None or not self._ready.is_set():
            return
        try:
            channel.sendall(data)
        except (OSError, EOFError, paramiko.SSHException):
            self.close()

    def resize(self, cols: int, rows: int) -> None:
        self._cols, self._rows = cols, rows
        channel = self._channel
        if channel is None or not self._ready.is_set():
            return
        try:
            channel.resize_pty(width=cols, height=rows)
        except (OSError, EOFError, paramiko.SSHException):
            pass

    def close(self) -> None:
        self._stop.set()
        self._ready.set()
        with self._lock:
            channel, client = self._channel, self._client
            self._channel, self._client = None, None
        for resource in (channel, client):
            if resource is not None:
                try:
                    resource.close()
                except (OSError, EOFError, paramiko.SSHException):
                    pass


class TerminalManager:
    """Пул сеансов веб-терминала и учёт открытых окон."""

    def __init__(self, host_getter: Callable[[str], dict[str, Any]]) -> None:
        self._hosts = host_getter
        self._lock = threading.Lock()
        self._sessions: set[TerminalSession] = set()
        self._pool = TrackedThreadPoolExecutor(max_workers=MAX_SESSIONS, thread_name_prefix="web-terminal",
                                               label="Терминалы веб-сервера", source="web")
        self._stopping = False

    def start(self, iid: str, loop: asyncio.AbstractEventLoop, output: asyncio.Queue,
              cols: int, rows: int) -> TerminalSession | None:
        """Запустить сеанс; None - достигнут лимит или сервер останавливается."""
        host = self._hosts(iid)
        device = Device.from_host(host)
        session = TerminalSession(device, loop, output, cols, rows)
        with self._lock:
            if self._stopping or len(self._sessions) >= MAX_SESSIONS:
                return None
            self._sessions.add(session)
        try:
            self._pool.submit(session.run, metadata={"type": "web_terminal", "host": device.host,
                                                     "device": device.name, "source": "web"})
        except RuntimeError:
            with self._lock:
                self._sessions.discard(session)
            return None
        return session

    def finish(self, session: TerminalSession) -> None:
        session.close()
        with self._lock:
            self._sessions.discard(session)

    def stop(self) -> None:
        with self._lock:
            self._stopping = True
            sessions = list(self._sessions)
            self._sessions.clear()
        for session in sessions:
            session.close()
        self._pool.shutdown(wait=False, cancel_futures=True)
