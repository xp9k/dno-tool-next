"""SSH к хосту для снимков: скрипт хоста через stdin, sudo и файл хода операции.

Скрипт `remote_snapshots.py` передаётся текстом в stdin `python3 -I -c <загрузчик>`
(ограничения длины командной строки нет), ответ - строка `DNOSNAP|<json>`.
Ход операции читается без sudo: файл `/run/dno-tool/snapshots/<op>.json` открыт для чтения.
"""

from __future__ import annotations

import base64
import json
import re
import shlex
import socket
import sys
import threading
import time
from dataclasses import dataclass
from pathlib import Path
from typing import Any

from core.commands.device import Device
from core.commands.executor_base import CredentialsResult, get_credentials, key_lookup_options
from core.commands.sudo_utils import should_use_sudo
from core.context import CtxTimer
from core.setup.transport import SetupTransport

SCRIPT = "remote_snapshots.py"
MARK = "DNOSNAP|"
PROGRESS_MARK = b"DNOSNAP-PROGRESS|"
ERROR_MARK = b"DNOSNAP-ERROR|"
RUN_DIR = "/run/dno-tool/snapshots"
INSTALLED = f"{RUN_DIR}/dno-snapshots.py"
# Те же метки, что у sudo мастера (core/setup/transport.py): запрос пароля в stderr, начало данных в stdout.
SUDO_PROMPT = b"DNO_SETUP_SUDO:"
READY = b"DNO_SETUP_READY\n"
CHUNK = 256 * 1024
LOADER = ("import sys;s=sys.stdin.read();"
          "exec(compile(s,'dno-snapshots','exec'),{'__name__':'__main__','SOURCE':s})")
OP_ID_RE = re.compile(r"^[0-9A-Za-z][0-9A-Za-z._-]{0,63}$")


class RemoteError(Exception):
    """Отказ хоста или SSH с текстом для окна."""


class Aborted(Exception):
    """Запуск отменён: соединение закрыто."""


def resource_text(name: str = SCRIPT, package: tuple[str, ...] = ("core", "hosts", "snapshots")) -> str:
    """Передаваемый на хост скрипт: в каталоге пакета или внутри сборки."""
    here = Path(__file__).resolve().parents[3]
    for path in (
        here.joinpath(*package, name),
        Path(getattr(sys, "_MEIPASS", ".")).joinpath(*package, name),
    ):
        if path.is_file():
            return path.read_text(encoding="utf-8")
    raise FileNotFoundError(name)


def script_command(*args: str) -> str:
    return " ".join(["python3", "-I", "-c", shlex.quote(LOADER), *(shlex.quote(arg) for arg in args)])


def parse_reply(code: int, out: str, err: str, mark: str = MARK) -> dict[str, Any]:
    """Ответ скрипта; ошибка скрипта, sudo или оболочки - RemoteError."""
    if code == -1:
        raise transport_error(err)
    for line in reversed(out.splitlines()):
        line = line.strip()
        if line.startswith(mark):
            try:
                data = json.loads(line[len(mark):])
            except ValueError:
                break
            if not isinstance(data, dict):
                break
            if data.get("error"):
                raise RemoteError(str(data["error"]))
            return data
    text = (err or out or "").strip()
    if code == 127 or "python3: command not found" in text or "python3: не найдена" in text:
        raise RemoteError("На хосте нет python3")
    tail = " ".join(text.splitlines()[-3:])
    raise RemoteError(tail or f"Скрипт завершился с кодом {code}")


def transport_error(name: str) -> Exception:
    if name == "InterruptedError":
        return Aborted()
    return RemoteError({
        "SudoPasswordRejected": "sudo отклонил пароль учётных данных",
        "PermissionError": "sudo требует пароль, а в учётных данных его нет",
        "TimeoutError": "Хост не ответил вовремя",
    }.get(name, f"Ошибка SSH ({name or 'нет связи'})"))


def connect_reason(error: Exception) -> str:
    import paramiko

    if isinstance(error, paramiko.AuthenticationException):
        return "Отказ авторизации SSH"
    if isinstance(error, (TimeoutError, socket.timeout)):
        return "Таймаут SSH"
    if isinstance(error, paramiko.ssh_exception.NoValidConnectionsError):
        return "SSH-порт недоступен"
    if isinstance(error, socket.gaierror):
        return "Ошибка разрешения имени"
    return f"Ошибка SSH ({type(error).__name__})"


@dataclass
class ConnectSettings:
    ssh_port: int = 22
    connect_timeout: float = 5
    auth_timeout: float = 10


class HostConnection:
    """Одно SSH-соединение с хостом; закрытие отменяет команды в пути."""

    def __init__(self, device: Device, settings: ConnectSettings, abort: threading.Event,
                 login: CredentialsResult | None = None) -> None:
        self.device = device
        self.settings = settings
        self.abort = abort
        # Вход вместо учётных данных хоста (временный ключ root режима обслуживания): другие ключи не пробуются.
        self.login = login
        self.ssh = None
        self.root: SetupTransport | None = None
        self.plain: SetupTransport | None = None
        self.password: str | None = None
        self.installed = False
        self._channels: set = set()
        self._channels_lock = threading.Lock()

    def open(self) -> "HostConnection":
        import paramiko

        if self.abort.is_set():
            raise Aborted()
        creds = self.login or get_credentials(self.device)
        lookup = {"look_for_keys": False, "allow_agent": False} if self.login else key_lookup_options()
        ssh = paramiko.SSHClient()
        ssh.set_missing_host_key_policy(paramiko.AutoAddPolicy())
        timer = CtxTimer(30.0, ssh.close)
        timer.daemon = True
        timer.start()
        try:
            ssh.connect(
                hostname=self.device.host,
                username=creds.username,
                password=creds.password,
                pkey=creds.private_key,
                port=self.device.port or self.settings.ssh_port,
                timeout=self.settings.connect_timeout,
                banner_timeout=self.settings.connect_timeout,
                auth_timeout=self.settings.auth_timeout,
                **lookup,
            )
        except Exception as error:  # noqa: BLE001 - причина входа уходит в окно
            ssh.close()
            if self.abort.is_set():
                raise Aborted() from None
            raise RemoteError(connect_reason(error)) from None
        finally:
            timer.cancel()
        # Проверка связи раз в 15 с: хост, пропавший из сети посреди операции (перезагрузка, обрыв), закрывает
        # соединение с ошибкой, а не оставляет ожидание ответа без конца.
        transport = ssh.get_transport()
        if transport is not None:
            transport.set_keepalive(15)
        self.ssh = ssh
        sudo = should_use_sudo(self.device, creds.username)
        self.password = creds.password
        self.root = SetupTransport(ssh, self.abort, use_sudo=sudo, password=creds.password)
        self.plain = SetupTransport(ssh, self.abort)
        return self

    def close(self) -> None:
        for transport in (self.root, self.plain):
            if transport is not None:
                transport.cancel()
        with self._channels_lock:
            channels = list(self._channels)
        for channel in channels:
            channel.close()
        if self.ssh is not None:
            self.ssh.close()

    def alive(self) -> bool:
        transport = self.ssh.get_transport() if self.ssh is not None else None
        return bool(transport and transport.is_active())

    def scan(self, timeout: float = 180) -> dict[str, Any]:
        assert self.root is not None
        return parse_reply(*self.root.run(script_command("scan"), timeout=timeout, stdin_data=resource_text()))

    def start(self, op: dict[str, Any], timeout: float = 90) -> dict[str, Any]:
        assert self.root is not None
        payload = base64.b64encode(json.dumps(op, ensure_ascii=False).encode("utf-8")).decode("ascii")
        return parse_reply(*self.root.run(script_command("start", payload), timeout=timeout,
                                          stdin_data=resource_text()))

    def status(self, op_id: str, ignore_abort: bool = True) -> dict[str, Any] | None:
        """Состояние операции; None - файла нет или связь оборвалась."""
        assert self.plain is not None
        if not OP_ID_RE.match(op_id):
            return None
        code, out, _err = self.plain.run(f"cat {RUN_DIR}/{op_id}.json", timeout=20, ignore_abort=ignore_abort)
        if code != 0:
            return None
        try:
            data = json.loads(out)
        except ValueError:
            return None
        return data if isinstance(data, dict) else None

    def cancel(self, op_id: str) -> bool:
        """Просить хост прервать операцию (файл отмены)."""
        assert self.root is not None
        if not OP_ID_RE.match(op_id):
            return False
        code, _out, _err = self.root.run(f"touch {RUN_DIR}/{op_id}.cancel", timeout=20, ignore_abort=True)
        return code == 0

    def users(self, timeout: float = 60) -> list[dict[str, Any]]:
        """Обычные пользователи хоста с домашними каталогами."""
        assert self.root is not None
        data = parse_reply(*self.root.run(script_command("users"), timeout=timeout, stdin_data=resource_text()))
        users = data.get("users")
        return [user for user in users if isinstance(user, dict)] if isinstance(users, list) else []

    def install_script(self) -> None:
        """Скрипт файлом на хосте: для передачи архивов stdin команды занят данными."""
        if self.installed:
            return
        assert self.root is not None
        code, _out, err = self.root.run(
            f"mkdir -p {RUN_DIR} && chmod 755 {RUN_DIR} && cat > {INSTALLED} && chmod 600 {INSTALLED}",
            timeout=60, stdin_data=resource_text())
        if code != 0:
            raise transport_error(err) if code == -1 else RemoteError(f"Скрипт не записан на хост: {err or code}")
        self.installed = True

    def stream(self, args: list[str], *, upload=None, upload_size: int = 0, download=None,
               on_progress=None, idle_timeout: float = 180) -> dict[str, Any] | None:
        """Команда скрипта с потоком данных: upload - файл в stdin, download - stdout в файл.

        Права root - sudo с паролем учётных данных (запрос в stderr), данные начинаются после
        метки готовности. Ход: on_progress(готово, всего) по строкам хода скрипта (скачивание)
        или по отправленным байтам (загрузка). Без download возвращается ответ скрипта.
        """
        assert self.ssh is not None and self.root is not None
        self.install_script()
        inner = "printf 'DNO_SETUP_READY\\n'; exec " + " ".join(
            ["python3", "-I", INSTALLED, *(shlex.quote(arg) for arg in args)])
        command = ("sudo -S -p 'DNO_SETUP_SUDO:' -- bash -c " if self.root.use_sudo else "bash -c ") + shlex.quote(inner)
        if self.abort.is_set():
            raise Aborted()
        transport = self.ssh.get_transport()
        if transport is None:
            raise RemoteError("Нет связи с хостом")
        channel = transport.open_session(timeout=30)
        with self._channels_lock:
            self._channels.add(channel)
        try:
            return self._stream(channel, command, upload, upload_size, download, on_progress, idle_timeout)
        except (OSError, EOFError) as error:
            if self.abort.is_set():
                raise Aborted() from None
            raise RemoteError(f"Связь с хостом прервалась ({type(error).__name__})") from None
        finally:
            with self._channels_lock:
                self._channels.discard(channel)
            channel.close()

    def _stream(self, channel, command, upload, upload_size, download, on_progress, idle_timeout):
        channel.exec_command(command)
        ready = False
        head = bytearray()
        err = bytearray()
        tail: list[str] = []
        stdout = bytearray()
        pending = b""
        sent = 0
        upload_done = upload is None
        eof_sent = False
        password_sent = False
        last = time.monotonic()
        report = 0.0

        def lines() -> None:
            while b"\n" in err:
                line, _, rest = bytes(err).partition(b"\n")
                err[:] = rest
                if line.startswith(PROGRESS_MARK):
                    parts = line[len(PROGRESS_MARK):].split(b"|")
                    if on_progress is not None and len(parts) == 2 and all(p.isdigit() for p in parts):
                        on_progress(int(parts[0]), int(parts[1]))
                    continue
                tail.append(line.decode("utf-8", "replace").strip())
                del tail[:-20]

        while True:
            if self.abort.is_set():
                channel.close()
                raise Aborted()
            moved = False
            if channel.recv_stderr_ready():
                err.extend(channel.recv_stderr(65536))
                moved = True
                if not ready and SUDO_PROMPT in err:
                    if password_sent:
                        raise RemoteError("sudo отклонил пароль учётных данных")
                    if self.password is None:
                        raise RemoteError("sudo требует пароль, а в учётных данных его нет")
                    channel.sendall((self.password + "\n").encode("utf-8"))
                    password_sent = True
                    err[:] = bytes(err).replace(SUDO_PROMPT, b"")
                lines()
            if channel.recv_ready():
                data = channel.recv(CHUNK)
                moved = True
                if not ready:
                    head.extend(data)
                    index = head.find(READY)
                    if index < 0:
                        data = b""
                    else:
                        ready = True
                        data = bytes(head[index + len(READY):])
                        head.clear()
                if data:
                    if download is not None:
                        download.write(data)
                    else:
                        stdout.extend(data)
            if ready and not upload_done:
                if not pending:
                    pending = upload.read(CHUNK)
                    if not pending:
                        channel.shutdown_write()
                        upload_done = eof_sent = True
                if pending and channel.send_ready():
                    count = channel.send(pending[:65536])
                    pending = pending[count:]
                    sent += count
                    moved = True
                    if on_progress is not None and time.monotonic() - report > 0.3:
                        on_progress(sent, upload_size)
                        report = time.monotonic()
            elif ready and not eof_sent:
                channel.shutdown_write()
                eof_sent = True
            # Код завершения сервер может прислать раньше последних данных вывода: конец - только
            # после EOF канала (или его закрытия) и пустых буферов.
            if (channel.exit_status_ready() and (channel.eof_received or channel.closed)
                    and not channel.recv_ready() and not channel.recv_stderr_ready()):
                break
            now = time.monotonic()
            if moved:
                last = now
            elif now - last > idle_timeout:
                raise RemoteError("Хост перестал отвечать")
            else:
                time.sleep(0.005)
        code = channel.recv_exit_status()
        if err:
            err.extend(b"\n")
            lines()
        if upload is not None and on_progress is not None:
            on_progress(sent, upload_size)
        if code != 0:
            for line in reversed(tail):
                if line.startswith(ERROR_MARK.decode()):
                    raise RemoteError(line[len(ERROR_MARK):])
            if download is None:
                parse_reply(code, stdout.decode("utf-8", "replace"), "\n".join(tail))
            raise RemoteError(" ".join(tail[-3:]) or f"Команда завершилась с кодом {code}")
        if download is None:
            return parse_reply(code, stdout.decode("utf-8", "replace"), "\n".join(tail))
        return None
