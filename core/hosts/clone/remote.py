"""SSH к хостам клонирования: короткие команды скрипта и неблокирующие каналы потоков.

Короткие команды (inspect, lease, prepare, finalize, authorize-*) идут текстом скрипта в stdin
"python3 -I -c <загрузчик>", ответ - строка "DNOCLONE|<json>". Потоковые (send, receive,
send-direct) запускают установленный файл скрипта: stdin или stdout заняты данными.
ScriptChannel держит такой канал без блокировок, чтобы один поток мог раздавать поток
источника нескольким целям (pump.py).
"""

from __future__ import annotations

import json
import shlex
import time
from collections import deque
from typing import Any, Callable

from core.hosts.snapshots.remote import (Aborted, ConnectSettings, HostConnection, RemoteError, parse_reply,
                                         resource_text, transport_error)

SCRIPT = "remote_clone.py"
PACKAGE = ("core", "hosts", "clone")
MARK = "DNOCLONE|"
PROGRESS_MARK = "DNOCLONE-PROGRESS|"
PHASE_MARK = "DNOCLONE-PHASE|"
ERROR_MARK = "DNOCLONE-ERROR|"
TARGET_MARK = "DNOCLONE-TARGET|"
STEP_MARK = "DNOCLONE-STEP|"
RUN_DIR = "/run/dno-tool/clone"
INSTALLED = f"{RUN_DIR}/dno-clone.py"
SUDO_PROMPT = b"DNO_SETUP_SUDO:"
READY = b"DNO_SETUP_READY\n"
LOADER = ("import sys;s=sys.stdin.read();"
          "exec(compile(s,'dno-clone','exec'),{'__name__':'__main__','SOURCE':s})")
WINDOW = 8 * 1024 * 1024
SEND_PIECE = 32 * 1024

__all__ = ["Aborted", "CloneConnection", "ConnectSettings", "RemoteError", "ScriptChannel", "script_text"]


def script_text() -> str:
    return resource_text(SCRIPT, PACKAGE)


def script_command(*args: str) -> str:
    return " ".join(["python3", "-I", "-c", shlex.quote(LOADER), *(shlex.quote(arg) for arg in args)])


class CloneConnection(HostConnection):
    """Соединение с хостом клонирования поверх соединения «Снимков ФС» (вход, sudo)."""

    def run_script(self, args: list[str], timeout: float = 600) -> dict[str, Any]:
        assert self.root is not None
        code, out, err = self.root.run(script_command(*args), timeout=timeout, stdin_data=script_text(), cwd="/")
        return parse_reply(code, out, err, mark=MARK)

    def run_quiet(self, args: list[str], timeout: float = 120) -> dict[str, Any] | None:
        """Команда уборки: идёт и после отмены, ошибка не поднимается."""
        assert self.root is not None
        if not self.alive():
            return None
        code, out, err = self.root.run(script_command(*args), timeout=timeout, stdin_data=script_text(),
                                       ignore_abort=True, cwd="/")
        try:
            return parse_reply(code, out, err, mark=MARK)
        except (RemoteError, Aborted):
            return None

    def install(self) -> None:
        """Скрипт файлом на хосте: потоковым командам stdin или stdout нужны для данных."""
        if self.installed:
            return
        assert self.root is not None
        code, _out, err = self.root.run(
            f"mkdir -p {RUN_DIR} && chmod 755 {RUN_DIR} && cat > {INSTALLED} && chmod 600 {INSTALLED}",
            timeout=60, stdin_data=script_text())
        if code != 0:
            raise transport_error(err) if code == -1 else RemoteError(f"Скрипт не записан на хост: {err or code}")
        self.installed = True

    def host_key(self) -> str:
        """Ключ хоста, который видело ядро: строка known_hosts без имени."""
        transport = self.ssh.get_transport() if self.ssh is not None else None
        if transport is None:
            return ""
        key = transport.get_remote_server_key()
        return f"{key.get_name()} {key.get_base64()}"

    def channel(self, args: list[str], data_out: bool = False, name: str = "") -> "ScriptChannel":
        return ScriptChannel(self, args, data_out=data_out, name=name)


class ScriptChannel:
    """Канал потоковой команды скрипта без блокировок.

    data_out: stdout после метки готовности - данные (источник), иначе в нём ответ скрипта.
    Вход: queue() кладёт куски, pump_send() отправляет, сколько примет окно канала;
    finish_input() закрывает stdin, когда очередь опустеет.
    """

    def __init__(self, connection: CloneConnection, args: list[str], data_out: bool = False, name: str = "") -> None:
        self.connection = connection
        self.args = args
        self.data_out = data_out
        self.name = name
        self.channel = None
        self.ready = False
        self.head = bytearray()
        self.err = bytearray()
        self.out = bytearray()
        self.buffer = bytearray()
        self.tail: list[str] = []
        self.error_line = ""
        self.progress: tuple[int, int] | None = None
        self.phase = ""
        self.target_lines: list[tuple[str, str, str]] = []
        self.password_sent = False
        self.pending: deque = deque()
        self.offset = 0
        self.pending_bytes = 0
        self.sent = 0
        self.closing = False
        self.input_closed = False
        self.last_send = time.monotonic()
        self.started_at = 0.0
        self.on_target: Callable[[str, str, str], None] | None = None
        # Ход очереди редактора разделов: номер шага, состояние, текст.
        self.on_step: Callable[[str, str, str], None] | None = None

    # --------------------------------------------------------------- запуск

    def start(self) -> "ScriptChannel":
        connection = self.connection
        assert connection.ssh is not None and connection.root is not None
        connection.install()
        inner = "printf 'DNO_SETUP_READY\\n'; exec " + " ".join(
            ["python3", "-I", INSTALLED, *(shlex.quote(arg) for arg in self.args)])
        # Из корня: процессы сеанса ядра не держат раздел, который разметка отключает (например /home).
        command = "cd / && " + ("sudo -S -p 'DNO_SETUP_SUDO:' -- bash -c " if connection.root.use_sudo else "bash -c ") \
            + shlex.quote(inner)
        if connection.abort.is_set():
            raise Aborted()
        transport = connection.ssh.get_transport()
        if transport is None or not transport.is_active():
            raise RemoteError("Нет связи с хостом")
        try:
            self.channel = transport.open_session(window_size=WINDOW, timeout=30)
        except TypeError:
            self.channel = transport.open_session(timeout=30)
        with connection._channels_lock:
            connection._channels.add(self.channel)
        self.channel.exec_command(command)
        self.started_at = time.monotonic()
        self.last_send = self.started_at
        return self

    def close(self) -> None:
        if self.channel is not None:
            with self.connection._channels_lock:
                self.connection._channels.discard(self.channel)
            try:
                self.channel.close()
            except Exception:  # noqa: BLE001 - канал уже закрыт
                pass

    # --------------------------------------------------------------- чтение

    def _lines(self, final: bool = False) -> None:
        if final and self.err and not self.err.endswith(b"\n"):
            self.err.extend(b"\n")
        while b"\n" in self.err:
            raw, _, rest = bytes(self.err).partition(b"\n")
            self.err[:] = rest
            line = raw.decode("utf-8", "replace").strip()
            if line.startswith(PROGRESS_MARK):
                parts = line[len(PROGRESS_MARK):].split("|")
                if len(parts) == 2 and all(p.isdigit() for p in parts):
                    self.progress = (int(parts[0]), int(parts[1]))
                continue
            if line.startswith(PHASE_MARK):
                self.phase = line[len(PHASE_MARK):]
                continue
            if line.startswith(TARGET_MARK):
                parts = line[len(TARGET_MARK):].split("|", 2)
                if len(parts) == 3:
                    self.target_lines.append((parts[0], parts[1], parts[2]))
                    if self.on_target is not None:
                        self.on_target(*parts)
                continue
            if line.startswith(STEP_MARK):
                parts = line[len(STEP_MARK):].split("|", 2)
                if len(parts) == 3 and parts[0].isdigit() and self.on_step is not None:
                    self.on_step(*parts)
                continue
            if line.startswith(ERROR_MARK):
                self.error_line = line[len(ERROR_MARK):]
            if line:
                self.tail.append(line)
                del self.tail[:-20]

    def poll(self) -> bool:
        """Принять stderr (и stdout до метки готовности или весь ответ); True - что-то пришло."""
        channel = self.channel
        if channel is None:
            return False
        moved = False
        while channel.recv_stderr_ready():
            self.err.extend(channel.recv_stderr(65536))
            moved = True
            if not self.ready and SUDO_PROMPT in self.err:
                if self.password_sent:
                    raise RemoteError("sudo отклонил пароль учётных данных")
                if self.connection.password is None:
                    raise RemoteError("sudo требует пароль, а в учётных данных его нет")
                channel.sendall((self.connection.password + "\n").encode("utf-8"))
                self.password_sent = True
                self.err[:] = bytes(self.err).replace(SUDO_PROMPT, b"")
        if moved:
            self._lines()
        while channel.recv_ready() and (not self.ready or not self.data_out):
            data = channel.recv(65536)
            moved = True
            if not data:
                break
            if not self.ready:
                self.head.extend(data)
                index = self.head.find(READY)
                if index < 0:
                    continue
                self.ready = True
                data = bytes(self.head[index + len(READY):])
                self.head.clear()
            if data:
                (self.buffer if self.data_out else self.out).extend(data)
        return moved

    def read(self, limit: int) -> bytes:
        """Данные stdout источника (после метки готовности); b"" - сейчас нечего."""
        if not self.ready or not self.data_out:
            return b""
        if self.buffer:
            data = bytes(self.buffer[:limit])
            del self.buffer[:limit]
            return data
        if self.channel is not None and self.channel.recv_ready():
            return self.channel.recv(limit)
        return b""

    def data_eof(self) -> bool:
        channel = self.channel
        return bool(self.ready and not self.buffer and channel is not None
                    and (channel.eof_received or channel.closed) and not channel.recv_ready())

    def exited(self) -> bool:
        channel = self.channel
        if channel is None:
            return False
        if channel.closed and not channel.recv_ready() and not channel.recv_stderr_ready():
            return True
        return bool(channel.exit_status_ready() and (channel.eof_received or channel.closed)
                    and not channel.recv_ready() and not channel.recv_stderr_ready() and not self.buffer)

    def code(self) -> int:
        channel = self.channel
        if channel is None or not channel.exit_status_ready():
            return -1
        return channel.recv_exit_status()

    def result(self) -> dict[str, Any]:
        """Ответ скрипта после выхода; ошибка - RemoteError."""
        self._lines(final=True)
        code = self.code()
        if code != 0 and self.error_line:
            raise RemoteError(self.error_line)
        if self.data_out:
            if code != 0:
                raise RemoteError(" ".join(self.tail[-3:]) or f"Команда завершилась с кодом {code}")
            return {}
        if code < 0 and not self.out:
            raise RemoteError("Связь с хостом прервалась")
        return parse_reply(code, self.out.decode("utf-8", "replace"), "\n".join(self.tail), mark=MARK)

    def error_text(self) -> str:
        try:
            self.result()
        except (RemoteError, Aborted) as error:
            return str(error) or type(error).__name__
        return ""

    # --------------------------------------------------------------- запись

    def queue(self, data: bytes) -> None:
        if data:
            self.pending.append(data)
            self.pending_bytes += len(data)

    def pump_send(self) -> bool:
        channel = self.channel
        if channel is None or not self.ready or self.input_closed:
            return False
        moved = False
        while self.pending and channel.send_ready():
            chunk = self.pending[0]
            piece = memoryview(chunk)[self.offset:self.offset + SEND_PIECE]
            count = channel.send(piece)
            if count <= 0:
                break
            moved = True
            self.offset += count
            self.sent += count
            self.pending_bytes -= count
            self.last_send = time.monotonic()
            if self.offset >= len(chunk):
                self.pending.popleft()
                self.offset = 0
        if self.closing and not self.pending:
            channel.shutdown_write()
            self.input_closed = True
            moved = True
        return moved

    def finish_input(self) -> None:
        self.closing = True
        self.pump_send()
