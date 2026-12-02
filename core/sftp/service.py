"""Сеансы окна «Обмен файлами»: SSH-соединение, листинг, операции, текст, терминал.

Окно клиента создаёт сеанс со своим идентификатором (`POST /sftp/sessions`), ядро
подключается в фоне и сообщает итог событием `sftp.connected`. Локальная панель
работает сразу: её листинг и операции выполняет ядро на этой же машине.

Одна операция за раз на сеанс. Ход - `sftp.progress` (без досылки), журнал -
`sftp.log`, вопрос о существующем объекте - `sftp.conflict` (ответ - запрос
клиента), итог - `sftp.finished`. Листинг панели новым запросом той же панели
отменяется. Терминал - интерактивная оболочка с PTY: вывод - `terminal.output`
по порядку, завершение - `terminal.closed`. Сеансы клиента закрываются вместе
с его потоком событий.
"""

from __future__ import annotations

import base64
import codecs
import errno
import hashlib
import logging
import socket
import threading
from core.context import CtxThread
import time
from dataclasses import dataclass, field
from typing import Any, Callable

import paramiko

from core.commands.device import Device
from core.commands.sftp_files import OperationControl, TransferCancelled
from core.errors import Busy, Invalid, NotFound
from core.session_user import SessionUser, as_user
from core.sftp.archive import ArchiveTask
from core.sftp.tasks import (
    ConflictRequest,
    DeleteTask,
    DirectoryTask,
    FileActionTask,
    SftpTask,
    TransferItem,
    TransferTask,
    connect_session,
)

log = logging.getLogger(__name__)

CONNECTED_EVENT = "sftp.connected"
PROGRESS_EVENT = "sftp.progress"
LOG_EVENT = "sftp.log"
CONFLICT_EVENT = "sftp.conflict"
FINISHED_EVENT = "sftp.finished"
TERMINAL_OUTPUT_EVENT = "terminal.output"
TERMINAL_CLOSED_EVENT = "terminal.closed"

MAX_REMOTE_TEXT_BYTES = 10 * 1024 * 1024
TEXT_CHANNEL_TIMEOUT = 20


def read_remote_text(sftp: Any, path: str) -> bytes:
    with sftp.open(path, "rb") as stream:
        data = stream.read(MAX_REMOTE_TEXT_BYTES + 1)
    if len(data) > MAX_REMOTE_TEXT_BYTES:
        raise ValueError("Файл превышает 10 МБ")
    return data


class _Terminal:
    """Интерактивная оболочка с PTY поверх SSH-соединения сеанса."""

    def __init__(self, transport: paramiko.Transport, publish: Callable[[str, dict], None], terminal_id: int) -> None:
        self._transport = transport
        self._publish = publish
        # Номер запуска: события прежней оболочки окно отличает от событий новой.
        self.terminal_id = terminal_id
        self._channel: paramiko.Channel | None = None
        self._running = False
        self._stop_event = threading.Event()
        self._lock = threading.Lock()
        # Размер, запрошенный окном до готовности оболочки: применяется после её запуска.
        self._pending_size: tuple[int, int] | None = None
        self._thread = CtxThread(target=self._run, name="sftp-terminal", daemon=True)

    def start(self) -> None:
        self._thread.start()

    def _run(self) -> None:
        try:
            control = OperationControl(self._stop_event.is_set, time.monotonic() + 10)
            control.check()
            channel = self._transport.open_session(timeout=10)
            channel.settimeout(0.5)
            with self._lock:
                self._channel = channel
            with control.watch(channel):
                channel.get_pty(term="xterm-256color", width=80, height=24)
                channel.invoke_shell()
            with self._lock:
                self._running = not self._stop_event.is_set()
                pending, self._pending_size = self._pending_size, None
            if pending is not None and self._running:
                try:
                    channel.resize_pty(width=pending[0], height=pending[1])
                except Exception:  # noqa: BLE001
                    pass
            decoder = codecs.getincrementaldecoder("utf-8")(errors="replace")
            while self._running and not self._stop_event.is_set():
                try:
                    data = channel.recv(4096)
                except socket.timeout:
                    continue
                if not data:
                    break
                text = decoder.decode(data)
                if text:
                    self._publish(TERMINAL_OUTPUT_EVENT, {"terminal_id": self.terminal_id, "data": text})
        except Exception as exc:  # noqa: BLE001 - причина в журнал, окну - «Сессия закрыта»
            if not self._stop_event.is_set():
                log.error("Ошибка терминала: %s", exc)
        finally:
            self._running = False
            with self._lock:
                channel, self._channel = self._channel, None
            if channel is not None:
                channel.close()
            self._publish(TERMINAL_CLOSED_EVENT, {"terminal_id": self.terminal_id, "message": "Сессия закрыта"})

    def send(self, text: str) -> None:
        with self._lock:
            channel = self._channel
        if channel is None or not self._running:
            return
        try:
            channel.send(text)
        except Exception as error:  # noqa: BLE001
            log.error("Ошибка отправки в терминал: %s", error)

    def resize(self, cols: int, rows: int) -> None:
        with self._lock:
            channel = self._channel
            if channel is None or not self._running:
                # Оболочка ещё запускается: размер применится после invoke_shell.
                self._pending_size = (cols, rows)
                return
        try:
            channel.resize_pty(width=cols, height=rows)
        except Exception:  # noqa: BLE001
            pass

    def stop(self) -> None:
        self._running = False
        self._stop_event.set()

    @property
    def alive(self) -> bool:
        return self._thread.is_alive()


@dataclass
class _Session:
    session_id: str
    client_id: str
    device: Device
    cancel_connect: threading.Event = field(default_factory=threading.Event)
    ssh: paramiko.SSHClient | None = None
    sftp: paramiko.SFTPClient | None = None
    home: str = "/"
    closed: bool = False
    operation: SftpTask | None = None
    op_id: str = ""
    conflicts: dict[str, ConflictRequest] = field(default_factory=dict)
    listings: dict[str, SftpTask] = field(default_factory=dict)
    terminal: _Terminal | None = None
    lock: threading.Lock = field(default_factory=threading.Lock)
    # Пользователь сеанса клиента: локальная панель работает от его имени (ядро от root).
    owner: SessionUser | None = None

    def transport(self) -> paramiko.Transport | None:
        return self.ssh.get_transport() if self.ssh is not None else None


def _entry_dict(entry: Any) -> dict[str, Any]:
    return {"name": entry.name, "mode": entry.mode, "size": entry.size, "mtime": entry.modified}


class SftpService:
    def __init__(self, hub: Any, hosts: Callable[[str], dict[str, Any]]) -> None:
        self._hub = hub
        self._hosts = hosts
        self._sessions: dict[str, _Session] = {}
        self._lock = threading.Lock()
        self._stopped = False
        self._terminal_seq = 0

    # --- Сеансы ---------------------------------------------------------------

    def _session(self, session_id: str, client_id: str | None = None) -> _Session:
        with self._lock:
            session = self._sessions.get(session_id)
        if session is None or session.closed or (client_id is not None and session.client_id != client_id):
            raise NotFound("Сеанс обмена файлами не найден")
        return session

    def _publish(self, session: _Session, event_type: str, data: dict[str, Any], *, volatile: bool = False) -> None:
        if session.closed or self._stopped:
            return
        payload = {"client_id": session.client_id, "session_id": session.session_id, **data}
        if volatile:
            self._hub.publish_volatile(event_type, payload)
        else:
            self._hub.publish(event_type, payload)

    def open(self, client_id: str, session_id: str, iid: str, owner: SessionUser | None = None) -> dict[str, Any]:
        if not session_id or len(session_id) > 64:
            raise Invalid("Нужен идентификатор сеанса")
        device = Device.from_host(self._hosts(iid))
        with self._lock:
            if self._stopped:
                raise Busy("Ядро завершает работу")
            if session_id in self._sessions:
                raise Busy("Сеанс с таким идентификатором уже есть")
            session = _Session(session_id, client_id, device, owner=owner)
            self._sessions[session_id] = session
        CtxThread(target=self._connect, args=(session,), name="sftp-connect", daemon=True).start()
        log.info("Обмен файлами: подключение к %s", device.host)
        return {"session_id": session_id}

    def _connect(self, session: _Session) -> None:
        try:
            ssh, sftp, home = connect_session(session.device, session.cancel_connect)
        except TransferCancelled:
            return
        except Exception as exc:  # noqa: BLE001 - текст ошибки показывает окно
            if not session.closed:
                log.warning("Обмен файлами: %s не подключён: %s", session.device.host, exc)
            self._publish(session, CONNECTED_EVENT, {"ok": False, "error": str(exc) or "Нет SSH-соединения"})
            return
        with session.lock:
            if session.closed:
                keep = False
            else:
                session.ssh, session.sftp, session.home = ssh, sftp, home
                keep = True
        if not keep:
            for resource in (sftp, ssh):
                try:
                    resource.close()
                except Exception:  # noqa: BLE001
                    pass
            return
        self._publish(session, CONNECTED_EVENT, {"ok": True, "home": home})

    def close(self, session_id: str, client_id: str | None = None) -> bool:
        with self._lock:
            session = self._sessions.get(session_id)
            if session is None or (client_id is not None and session.client_id != client_id):
                return False
            self._sessions.pop(session_id, None)
        self._shutdown(session)
        return True

    def _shutdown(self, session: _Session) -> None:
        """Отмена всего, что идёт в сеансе; соединение закрывается после операций."""
        with session.lock:
            session.closed = True
            operation = session.operation
            conflicts = list(session.conflicts.values())
            listings = list(session.listings.values())
            terminal, session.terminal = session.terminal, None
        session.cancel_connect.set()
        for task in [operation, *listings]:
            if task is not None:
                task.cancel()
        for request in conflicts:
            request.decision = "cancel"
            request.ready.set()
        if terminal is not None:
            terminal.stop()
        CtxThread(target=self._close_connection, args=(session, operation, terminal),
                         name="sftp-close", daemon=True).start()

    @staticmethod
    def _close_connection(session: _Session, operation: SftpTask | None, terminal: _Terminal | None) -> None:
        # Операция и терминал сами закрывают свои каналы; соединение - после них.
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline:
            busy = (session.operation is not None) or (terminal is not None and terminal.alive)
            if not busy:
                break
            time.sleep(0.05)
        for resource in (session.sftp, session.ssh):
            if resource is not None:
                try:
                    resource.close()
                except Exception:  # noqa: BLE001
                    pass
        session.sftp = session.ssh = None

    def close_client(self, client_id: str) -> None:
        """Клиент отключился: его сеансы закрываются."""
        with self._lock:
            ids = [sid for sid, session in self._sessions.items() if session.client_id == client_id]
        for session_id in ids:
            self.close(session_id)

    def stop(self) -> None:
        with self._lock:
            self._stopped = True
            sessions = list(self._sessions.values())
            self._sessions.clear()
        for session in sessions:
            self._shutdown(session)

    # --- Листинг ---------------------------------------------------------------

    def list_dir(self, session_id: str, client_id: str, path: str, remote: bool, panel: str) -> dict[str, Any]:
        session = self._session(session_id, client_id)
        transport = session.transport() if remote else None
        if remote and transport is None:
            raise Busy("Нет SSH-соединения")
        task = DirectoryTask(transport, path, remote)
        key = panel or ("remote" if remote else "local")
        with session.lock:
            previous = session.listings.get(key)
            session.listings[key] = task
        if previous is not None:
            previous.cancel()
        try:
            with as_user(session.owner):
                task.run()
        finally:
            with session.lock:
                if session.listings.get(key) is task:
                    session.listings.pop(key, None)
        result = task.result
        if result.success:
            return {"ok": True, "path": task.normalized_path, "entries": [_entry_dict(e) for e in task.entries]}
        return {"ok": False, "cancelled": result.cancelled, "error": result.message}

    # --- Операции ---------------------------------------------------------------

    def start_operation(self, session_id: str, client_id: str, op_id: str, kind: str,
                        options: dict[str, Any]) -> dict[str, Any]:
        session = self._session(session_id, client_id)
        if not op_id or len(op_id) > 64:
            raise Invalid("Нужен идентификатор операции")
        task = self._build_task(session, kind, options)
        with session.lock:
            if session.operation is not None:
                raise Busy("Дождитесь завершения или отмените текущую операцию.")
            session.operation = task
            session.op_id = op_id
        task.on_progress = lambda percent, message: self._publish(
            session, PROGRESS_EVENT, {"op_id": op_id, "percent": percent, "message": message}, volatile=True)
        task.on_log = lambda message: self._publish(session, LOG_EVENT, {"op_id": op_id, "message": message})
        task.on_conflict = lambda request: self._ask_conflict(session, op_id, request)
        CtxThread(target=self._run_operation, args=(session, op_id, kind, task),
                         name="sftp-operation", daemon=True).start()
        return {"op_id": op_id, "badge": task.badge, "description": task.description}

    def _build_task(self, session: _Session, kind: str, options: dict[str, Any]) -> SftpTask:
        def remote_transport(remote: bool) -> paramiko.Transport | None:
            if not remote:
                return None
            transport = session.transport()
            if transport is None:
                raise Busy("Нет SSH-соединения")
            return transport

        try:
            if kind == "transfer":
                local = bool(options.get("local"))
                items = [TransferItem(str(item["source"]), str(item["destination"]), bool(item.get("is_dir")))
                         for item in options.get("items") or []]
                return TransferTask(remote_transport(not local), items, bool(options.get("upload")), local=local)
            if kind == "delete":
                remote = bool(options.get("remote"))
                paths = [(str(path), bool(is_dir)) for path, is_dir in options.get("paths") or []]
                return DeleteTask(remote_transport(remote), paths, remote)
            if kind == "file":
                remote = bool(options.get("remote"))
                paths = [(str(source), str(destination)) for source, destination in options.get("paths") or []]
                mode = int(options.get("mode", 0o644))
                owner = options.get("owner")
                group = options.get("group")
                return FileActionTask(remote_transport(remote), remote, str(options.get("operation") or ""), paths,
                                      mode=mode, owner=None if owner is None else str(owner),
                                      group=None if group is None else str(group))
            if kind == "archive":
                remote = bool(options.get("remote"))
                return ArchiveTask(remote_transport(remote), str(options.get("operation") or ""),
                                   str(options.get("path") or ""), str(options.get("archive_path") or ""), remote)
        except (KeyError, TypeError, ValueError) as error:
            raise Invalid(f"Неверные параметры операции: {error}") from None
        raise Invalid(f"Неизвестная операция: {kind}")

    def _ask_conflict(self, session: _Session, op_id: str, request: ConflictRequest) -> None:
        conflict_id = f"{op_id}:{id(request)}"
        with session.lock:
            if session.closed or (session.operation is not None and session.operation.cancelled):
                request.ready.set()
                return
            session.conflicts[conflict_id] = request
        self._publish(session, CONFLICT_EVENT, {"op_id": op_id, "conflict_id": conflict_id, "source": request.source,
                                                "destination": request.destination, "is_dir": request.is_dir})

    def answer_conflict(self, session_id: str, client_id: str, conflict_id: str, decision: str, apply_all: bool) -> bool:
        if decision not in ("replace", "skip", "cancel"):
            raise Invalid("Решение: replace, skip или cancel")
        session = self._session(session_id, client_id)
        with session.lock:
            request = session.conflicts.pop(conflict_id, None)
        if request is None:
            return False
        request.decision = decision
        request.apply_all = bool(apply_all)
        request.ready.set()
        return True

    def cancel_operation(self, session_id: str, client_id: str, op_id: str) -> bool:
        session = self._session(session_id, client_id)
        with session.lock:
            task = session.operation if session.op_id == op_id else None
            conflicts = list(session.conflicts.values()) if task is not None else []
            if task is not None:
                session.conflicts.clear()
        if task is None:
            return False
        task.cancel()
        for request in conflicts:
            request.ready.set()
        return True

    def _run_operation(self, session: _Session, op_id: str, kind: str, task: SftpTask) -> None:
        try:
            with as_user(session.owner):
                task.run()
        finally:
            with session.lock:
                session.operation = None
                session.op_id = ""
                session.conflicts.clear()
        attributes = task.attributes_dict() if isinstance(task, FileActionTask) else None
        self._publish(session, FINISHED_EVENT, {
            "op_id": op_id, "kind": kind, "operation": getattr(task, "operation", ""),
            "result": task.result.to_dict(), "attributes": attributes})

    # --- Текстовые файлы ---------------------------------------------------------

    def _text_channel(self, session: _Session) -> paramiko.SFTPClient:
        transport = session.transport()
        if transport is None or not transport.is_active():
            raise Busy("Нет SSH-соединения")
        sftp = paramiko.SFTPClient.from_transport(transport)
        if sftp is None:
            raise Busy("Нет SSH-соединения")
        sftp.get_channel().settimeout(TEXT_CHANNEL_TIMEOUT)
        return sftp

    def load_text(self, session_id: str, client_id: str, path: str) -> dict[str, Any]:
        """Байты удалённого файла (не больше 10 МБ) отдельным каналом."""
        session = self._session(session_id, client_id)
        sftp = None
        try:
            sftp = self._text_channel(session)
            data = read_remote_text(sftp, path)
            return {"ok": True, "data": base64.b64encode(data).decode("ascii")}
        except Busy:
            raise
        except Exception as exc:  # noqa: BLE001 - текст ошибки показывает редактор
            return {"ok": False, "error": str(exc)}
        finally:
            if sftp is not None:
                try:
                    sftp.close()
                except Exception:  # noqa: BLE001
                    pass

    def save_text(self, session_id: str, client_id: str, path: str, data_b64: str, baseline_b64: str,
                  force: bool) -> dict[str, Any]:
        """Записать файл, если на сервере он не изменился с загрузки (или force).

        Запись по существующему пути сохраняет права и следует символической ссылке.
        Между проверкой и записью сторонний процесс может изменить файл.
        """
        session = self._session(session_id, client_id)
        try:
            data = base64.b64decode(data_b64 or "", validate=True)
            baseline = base64.b64decode(baseline_b64 or "", validate=True)
        except ValueError:
            raise Invalid("Данные файла - base64") from None
        sftp = None
        try:
            sftp = self._text_channel(session)
            if len(data) > MAX_REMOTE_TEXT_BYTES:
                raise ValueError("Файл превышает 10 МБ")
            if not force:
                try:
                    current = read_remote_text(sftp, path)
                except OSError as exc:
                    if exc.errno != errno.ENOENT:
                        raise
                    current = None
                except ValueError:
                    return {"ok": True, "result": "conflict", "message": "Файл на сервере теперь превышает 10 МБ."}
                if current != baseline:
                    message = "Файл удалён с сервера." if current is None else "Файл на сервере изменён."
                    return {"ok": True, "result": "conflict", "message": message}
            with sftp.open(path, "wb") as stream:
                stream.write(data)
                stream.flush()
            return {"ok": True, "result": "saved", "sha256": hashlib.sha256(data).hexdigest()}
        except Busy:
            raise
        except Exception as exc:  # noqa: BLE001
            return {"ok": False, "error": str(exc)}
        finally:
            if sftp is not None:
                try:
                    sftp.close()
                except Exception:  # noqa: BLE001
                    pass

    # --- Терминал ------------------------------------------------------------------

    def start_terminal(self, session_id: str, client_id: str) -> dict[str, Any]:
        session = self._session(session_id, client_id)
        transport = session.transport()
        if transport is None:
            raise Busy("Нет SSH-соединения")
        with session.lock:
            if session.terminal is not None and session.terminal.alive:
                raise Busy("Терминал уже запущен")
            with self._lock:
                self._terminal_seq += 1
                terminal_id = self._terminal_seq
            terminal = _Terminal(transport, lambda event, data: self._publish(session, event, data), terminal_id)
            session.terminal = terminal
        terminal.start()
        return {"terminal_id": terminal_id}

    def terminal_input(self, session_id: str, client_id: str, data: str) -> None:
        session = self._session(session_id, client_id)
        terminal = session.terminal
        if terminal is not None:
            terminal.send(data)

    def terminal_resize(self, session_id: str, client_id: str, cols: int, rows: int) -> None:
        session = self._session(session_id, client_id)
        terminal = session.terminal
        if terminal is not None:
            terminal.resize(max(1, cols), max(1, rows))

    def stop_terminal(self, session_id: str, client_id: str) -> None:
        session = self._session(session_id, client_id)
        with session.lock:
            terminal, session.terminal = session.terminal, None
        if terminal is not None:
            terminal.stop()
