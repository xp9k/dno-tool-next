"""Транспорт брокера в Windows: именованный канал, клиент опознаётся имперсонацией.

Канал создаётся службой (SYSTEM) и принимает обычных пользователей машины (не сетевых клиентов).
Клиент подключается как к файлу, отправляет строку JSON и читает ответ. По каналу служба узнаёт
SID клиента (ImpersonateNamedPipeClient, токен потока) и его процесс, открывает копию токена для
работы с файлами пользователя и сразу возвращается к своему токену.
"""

from __future__ import annotations

import ctypes
import logging
import os
import re
import sys
import threading

from core.context import CtxThread
from core.service.broker import MAX_LINE, Broker, Peer, encode, error

if sys.platform != "win32":  # pragma: no cover - модуль нужен только в Windows
    raise ImportError("core.service.broker_win работает только в Windows")

from core.service import winapi  # noqa: E402
from core.service.winidentity import WinUser  # noqa: E402

log = logging.getLogger(__name__)

DEFAULT_NAME = r"\\.\pipe\dno-core-broker"
ENDPOINT_ENV = "DNO_BROKER_ENDPOINT"
READ_TIMEOUT = 5.0
# Полный доступ SYSTEM и администраторам, вошедшим пользователям - чтение и запись (подключение и обмен).
SDDL = "D:(A;;GA;;;SY)(A;;GA;;;BA)(A;;GRGW;;;AU)"
# Служебные учётные записи: брокер им данные не открывает.
DENIED_SIDS = frozenset({"S-1-5-18", "S-1-5-19", "S-1-5-20", "S-1-5-7", "S-1-1-0", "S-1-5-2", "S-1-5-1"})
DENIED_PREFIXES = ("S-1-5-80-", "S-1-5-82-", "S-1-5-83-", "S-1-5-90-", "S-1-5-96-")
GUEST_SID = re.compile(r"^S-1-5-21-[\d-]+-501$")


def endpoint_name() -> str:
    return os.environ.get(ENDPOINT_ENV, "").strip() or DEFAULT_NAME


def denied_reason(sid: str) -> str:
    """Причина отказа служебной учётной записи; пусто - можно."""
    if sid in DENIED_SIDS or sid.startswith(DENIED_PREFIXES) or GUEST_SID.match(sid):
        return "Служебным и гостевым учётным записям доступ к данным пользователя закрыт"
    return ""


def identify(pipe) -> Peer:
    """Клиент канала: SID, имя, профиль, процесс и копия токена для имперсонации."""
    pid = ctypes.c_ulong()
    if not winapi.kernel32.GetNamedPipeClientProcessId(pipe, ctypes.byref(pid)):
        pid.value = 0
    if not winapi.advapi32.ImpersonateNamedPipeClient(pipe):
        raise winapi.last_error()
    token = None
    try:
        # OpenAsSelf: проверка доступа к токену идёт от имени службы, а не клиента.
        token = winapi.current_thread_token(winapi.TOKEN_QUERY | winapi.TOKEN_DUPLICATE)
        if token is None:
            raise OSError("Токен клиента канала недоступен (уровень имперсонации ниже SecurityImpersonation)")
        sid, name = winapi.token_sid(token)
        denied = denied_reason(sid)
        if denied:
            return Peer(WinUser(sid, name, ""), pid.value or None, denied)
        home = winapi.profile_directory(token)
        duplicate = winapi.duplicate_for_impersonation(token)
        # Повышенный токен (UAC) - клиент администратора: его данные те же, а параметры машины он может менять.
        return Peer(WinUser(sid, name, home, duplicate), pid.value or None, admin=winapi.token_elevated(token))
    finally:
        winapi.advapi32.RevertToSelf()
        winapi.close(token)


class WindowsBrokerServer:
    """Принимает соединения на именованном канале и передаёт запросы брокеру."""

    def __init__(self, broker: Broker, name: str | None = None, *, sddl: str = SDDL) -> None:
        self.broker = broker
        self.name = name or endpoint_name()
        self._sddl = sddl
        self._thread: threading.Thread | None = None
        self._stopping = threading.Event()
        self._first = True

    def _create_instance(self):
        descriptor = ctypes.c_void_p()
        if not winapi.advapi32.ConvertStringSecurityDescriptorToSecurityDescriptorW(
                self._sddl, winapi.SDDL_REVISION_1, ctypes.byref(descriptor), None):
            raise winapi.last_error()
        try:
            attributes = winapi.SECURITY_ATTRIBUTES(ctypes.sizeof(winapi.SECURITY_ATTRIBUTES), descriptor, False)
            mode = winapi.PIPE_ACCESS_DUPLEX | (winapi.FILE_FLAG_FIRST_PIPE_INSTANCE if self._first else 0)
            flags = winapi.PIPE_TYPE_BYTE | winapi.PIPE_READMODE_BYTE | winapi.PIPE_WAIT | winapi.PIPE_REJECT_REMOTE_CLIENTS
            handle = winapi.kernel32.CreateNamedPipeW(self.name, mode, flags, winapi.PIPE_UNLIMITED_INSTANCES,
                                                      MAX_LINE + 1024, MAX_LINE + 1024, 0, ctypes.byref(attributes))
        finally:
            winapi.kernel32.LocalFree(descriptor)
        if handle in (None, winapi.INVALID_HANDLE_VALUE):
            raise winapi.last_error()
        self._first = False
        return handle

    def start(self) -> None:
        # Первый экземпляр создаётся сразу: ошибка (канал занят чужим процессом) видна при запуске.
        first = self._create_instance()
        self._thread = CtxThread(target=self._serve, args=(first,), name="broker-accept", daemon=True)
        self._thread.start()
        log.info("Брокер службы слушает %s", self.name)

    def stop(self) -> None:
        self._stopping.set()
        # Пустое подключение будит поток, который ждёт клиента.
        handle = winapi.kernel32.CreateFileW(self.name, winapi.GENERIC_READ | winapi.GENERIC_WRITE, 0, None,
                                             winapi.OPEN_EXISTING, 0, None)
        if handle not in (None, winapi.INVALID_HANDLE_VALUE):
            winapi.close(handle)
        if self._thread is not None:
            self._thread.join(5)

    def _serve(self, pipe) -> None:
        while not self._stopping.is_set():
            connected = winapi.kernel32.ConnectNamedPipe(pipe, None) or ctypes.get_last_error() == winapi.ERROR_PIPE_CONNECTED
            if self._stopping.is_set():
                winapi.close(pipe)
                return
            if not connected:
                winapi.close(pipe)
            else:
                CtxThread(target=self._handle, args=(pipe,), name="broker-client", daemon=True).start()
            try:
                pipe = self._create_instance()
            except OSError:
                log.exception("Брокер не создал экземпляр канала")
                return

    def _handle(self, pipe) -> None:
        done = threading.Event()

        def watchdog() -> None:
            if not done.wait(READ_TIMEOUT):
                # Клиент молчит: закрытие канала прерывает ожидание чтения.
                winapi.kernel32.DisconnectNamedPipe(pipe)

        timer = CtxThread(target=watchdog, name="broker-timeout", daemon=True)
        timer.start()
        peer: Peer | None = None
        try:
            line = _read_line(pipe)
            if line is None:
                return
            peer = identify(pipe)
            response = self.broker.handle(peer, line)
            _write(pipe, encode(response))
            winapi.kernel32.FlushFileBuffers(pipe)
        except OSError as exc:
            log.debug("Соединение брокера прервано: %s", exc)
            try:
                _write(pipe, encode(error("failed", str(exc))))
            except OSError:
                pass
        except Exception:  # noqa: BLE001 - соединение закрывается, служба продолжает работу
            log.exception("Ошибка соединения брокера")
        finally:
            done.set()
            winapi.kernel32.DisconnectNamedPipe(pipe)
            winapi.close(pipe)
            # Токен нужен только на время запроса: runtime пользователя получил свою копию (если открывался).
            if peer is not None and isinstance(peer.identity, WinUser) and not self._token_kept(peer):
                peer.identity.close()

    def _token_kept(self, peer: Peer) -> bool:
        """Токен остаётся живым, если runtime пользователя уже хранит идентичность этого запроса."""
        tenant = self.broker.manager.get(peer.identity)
        return tenant is not None and tenant.identity is peer.identity


def _read_line(pipe) -> bytes | None:
    data = b""
    buffer = ctypes.create_string_buffer(1024)
    count = ctypes.c_ulong()
    while b"\n" not in data and len(data) <= MAX_LINE:
        if not winapi.kernel32.ReadFile(pipe, buffer, len(buffer), ctypes.byref(count), None) or not count.value:
            break
        data += buffer.raw[:count.value]
    if not data:
        return None
    line = data.split(b"\n", 1)[0]
    return line if len(line) <= MAX_LINE else data[:MAX_LINE + 1]


def _write(pipe, payload: bytes) -> None:
    written = ctypes.c_ulong()
    if not winapi.kernel32.WriteFile(pipe, payload, len(payload), ctypes.byref(written), None):
        raise winapi.last_error()
