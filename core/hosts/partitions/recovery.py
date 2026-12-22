"""Временный TLS-канал одного хоста. Повторный запрос с тем же id получает сохранённый ответ."""

from __future__ import annotations

import base64
import contextlib
import errno
import json
import queue
import secrets
import socket
import ssl
import threading
import time
from concurrent.futures import Future
from types import SimpleNamespace
from typing import Any, Callable


from core.hosts.clone.remote import RemoteError

from core import tls_key
from core.nodes.transport import load_node_tls
from core.setup import recovery_image, recovery_keys


def local_address(host: str) -> str:
    """Выбираем интерфейс по маршруту к хосту без отправки пакетов."""
    try:
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as route:
            route.connect((host, recovery_keys.DEFAULT_PORT))
            return route.getsockname()[0]
    except OSError as error:
        raise RemoteError(f"Не удалось определить маршрут к хосту {host}") from error


def _tls_context(direct: bool = False) -> ssl.SSLContext:
    """Обе стороны проверяют сертификат собеседника до обмена командами."""
    config = SimpleNamespace(ssl=ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT if direct else ssl.PROTOCOL_TLS_SERVER))
    if direct:
        config.ssl.check_hostname = False
    config.load = lambda: config.ssl.load_cert_chain(config.ssl_certfile, config.ssl_keyfile)
    context = load_node_tls(config, tls_key.private_key())
    context.load_verify_locations(cadata=base64.b64decode(recovery_image.AGENT_CERT_DER, validate=True))
    context.verify_mode = ssl.CERT_REQUIRED
    # Сертификаты закреплены, срок не проверяется (X509_V_FLAG_NO_CHECK_TIME): так же делает Recovery,
    # у которого часы компьютера бывают сброшены.
    context.verify_flags |= 0x200000
    return context


class RecoveryOffline(RemoteError):
    """Соединение с Recovery не отвечает. Recovery набирает ядро сам, пока ждёт сервер."""


class RecoveryLink:
    """Канал ядра к Recovery одного хоста: прямое подключение ядра (direct), соединения хоста через общий
    слушатель ядра (shared) или то и другое сразу.

    shared - постоянный слушатель ядра (recovery_server.RecoveryListener): своего порта нет, соединения хоста
    (первое и повторные после обрыва) слушатель отдаёт сюда (offer) уже проверенными по TLS и сопоставленными
    с хостом. При direct и shared вместе соединение хоста берётся первым, а без него ядро подключается само:
    канал работает, если связь открыта хотя бы в одну сторону. Состояние канала нигде не сохраняется: после
    перезапуска ядра Recovery подключается к нему сам."""

    def __init__(self, address: str, op: str, *, host: str, port: int = 0, direct: bool = False,
                 shared: Any = None) -> None:
        self.direct = direct
        self.shared = shared
        self._offers: queue.Queue[tuple[Any, Any, str] | None] = queue.Queue()
        self.context = _tls_context(direct)
        self._expected = socket.gethostbyname(host)
        # Текущий адрес хоста из списка хостов: правка адреса действует на следующей попытке связи.
        self.locate: Callable[[], str] | None = None
        self.listener: socket.socket | None = None
        if self.shared is not None:
            port = port or self.shared.port or recovery_keys.DEFAULT_PORT
        elif not direct:
            try:
                self.listener = socket.create_server((address, port or recovery_keys.DEFAULT_PORT), backlog=3)
            except OSError as error:
                if port or error.errno not in (errno.EADDRINUSE, 10048):
                    raise RemoteError(f"Не удалось открыть порт ядра на {address}. Проверьте сеть") from error
                self.listener = socket.create_server((address, 0), backlog=3)
            self.listener.settimeout(1)
            port = self.listener.getsockname()[1]
        self.request = dict(peer=address, port=port or recovery_keys.DEFAULT_PORT, op=op)
        self.peer = ""
        self.lock = threading.Lock()
        self._inspect_lock = threading.Lock()
        self._inspection: Future[dict[str, Any]] | None = None
        self.sock: ssl.SSLSocket | None = None
        self.reader: Any = None
        self.closed = False
        self.wake_watch = threading.Event()
        self.last_response = 0.0
        # boot_id системы до перезагрузки в Recovery: тот же хост по SSH с другим boot_id загрузил систему.
        self.boot_before = ""
        self.machine_before = ""

    def _disconnect(self) -> None:
        if self.reader:
            self.reader.close()
        if self.sock:
            self.sock.close()
        self.sock = None

    def core_address(self) -> str:
        """Адрес этой машины в соединении с хостом: на нём хост может открыть другие службы ядра."""
        sock = self.sock
        if sock is not None:
            with contextlib.suppress(OSError):
                return str(sock.getsockname()[0])
        return str(self.request["peer"])

    def peer_address(self) -> str:
        """Адрес хоста, с которого ждём соединение (адрес из списка хостов на момент создания)."""
        return self._expected

    def offer(self, sock: Any, reader: Any, peer: str) -> bool:
        """Новое соединение хоста от общего слушателя. Прежнее (оборванное) закрывается, если канал свободен;
        занятый канал заметит обрыв сам и возьмёт новое из очереди."""
        if self.closed or self.shared is None:
            return False
        self._offers.put((sock, reader, peer))
        if self.lock.acquire(blocking=False):
            try:
                if self.sock is not None:
                    self._disconnect()
            finally:
                self.lock.release()
        self.wake_watch.set()
        return True

    def _drain_offers(self) -> None:
        while True:
            try:
                item = self._offers.get_nowait()
            except queue.Empty:
                return
            if item is not None:
                for part in (item[1], item[0]):
                    with contextlib.suppress(OSError):
                        part.close()

    def shutdown(self) -> None:
        self.closed = True
        self.wake_watch.set()
        self._offers.put(None)
        if self.listener is not None:
            self.listener.close()
        sock = self.sock
        if sock:
            with contextlib.suppress(OSError):
                sock.shutdown(socket.SHUT_RDWR)
        if self.lock.acquire(blocking=False):
            try:
                self._disconnect()
            finally:
                self.lock.release()
        self._drain_offers()

    def _read(self) -> dict[str, Any]:
        line = self.reader.readline(16 * 1024 * 1024)
        if not line.endswith(b"\n"):
            raise OSError("Связь с Recovery прервалась")
        data = json.loads(line)
        if not isinstance(data, dict):
            raise ValueError("Неверный ответ Recovery")
        return data

    def _refresh_address(self) -> None:
        if self.locate is None:
            return
        try:
            self._expected = socket.gethostbyname(self.locate())
        except Exception:  # noqa: BLE001 - хост удалён или имя не разрешается: остаётся прежний адрес
            pass

    def _take_offer(self, deadline: float, wait: bool = True) -> bool:
        """Соединение хоста от общего слушателя; из нескольких берётся последнее. Без wait - только уже
        пришедшее (False, если его нет)."""
        while not self.closed:
            left = deadline - time.monotonic()
            if wait and left <= 0:
                raise TimeoutError("Recovery не подключился")
            try:
                item = self._offers.get(timeout=min(1.0, left)) if wait else self._offers.get_nowait()
            except queue.Empty:
                if not wait:
                    return False
                continue
            if item is None:
                break
            while True:
                try:
                    newer = self._offers.get_nowait()
                except queue.Empty:
                    break
                if newer is None:
                    self._offers.put(None)
                    break
                for part in (item[1], item[0]):
                    with contextlib.suppress(OSError):
                        part.close()
                item = newer
            sock, reader, peer = item
            sock.settimeout(max(0.1, min(8, deadline - time.monotonic())))
            self.sock, self.reader, self.peer = sock, reader, peer
            return True
        raise OSError("Сеанс Recovery закрыт")

    def _open(self, deadline: float) -> None:
        if self.shared is not None:
            if not self.direct:
                self._take_offer(deadline)
                return
            if self._take_offer(deadline, wait=False):
                return
        self._refresh_address()
        if self.direct:
            peer = (self._expected, self.request["port"])
            raw = socket.create_connection(peer, timeout=max(0.1, min(2, deadline - time.monotonic())))
        else:
            assert self.listener is not None
            raw, peer = self.listener.accept()
        with raw:
            if peer[0] != self._expected:
                raise ValueError("Подключился другой хост Recovery")
            raw.settimeout(max(0.1, min(8, deadline - time.monotonic())))
            self.sock = self.context.wrap_socket(raw, server_side=not self.direct)
        self.reader = self.sock.makefile("rb")
        self.peer = peer[0]

    def inspect(self, boot_id: str) -> dict[str, Any]:
        """Одновременные открытия редактора ждут один анализ, включая первый после входа."""
        with self._inspect_lock:
            first = self._inspection is None
            if self._inspection is None:
                self._inspection = Future()
            pending = self._inspection
        if not first:
            return pending.result()
        try:
            # Короткая проверка перед долгим анализом отличает пропавший хост от медленного диска.
            status = self.run_script(["agent-status"], timeout=6)
            if status.get("boot_id") != boot_id:
                raise RecoveryOffline("Сеанс Recovery сменился: Recovery на хосте загружен заново")
            data = self.run_script(["inspect"], timeout=600)
            pending.set_result(data)
            return data
        except Exception as error:
            pending.set_exception(error)
            raise
        finally:
            with self._inspect_lock:
                self._inspection = None

    def run_script(self, args: list[str], timeout: float = 600, on_step: Any = None) -> dict[str, Any]:
        if not self.lock.acquire(timeout=min(timeout, 10)):
            raise RemoteError("Recovery занят")
        try:
            identifier = secrets.token_hex(16)
            message = json.dumps(dict(id=identifier, args=args)).encode() + b"\n"
            deadline = time.monotonic() + timeout
            while not self.closed and time.monotonic() < deadline:
                connected = self.sock is not None
                try:
                    if self.sock is None:
                        self._open(deadline)
                    assert self.sock is not None
                    self.sock.settimeout(max(1, deadline - time.monotonic()))
                    self.sock.sendall(message)
                    while True:
                        data = self._read()
                        if data.get("id") != identifier:
                            raise ValueError("Неверный номер ответа")
                        if data.get("error"):
                            raise RemoteError(str(data["error"]))
                        if "step" in data:
                            if on_step:
                                on_step(*data["step"])
                            continue
                        result = dict(data["result"])
                        self.last_response = time.time()
                        return result
                except (OSError, ValueError, KeyError) as error:
                    self._disconnect()
                    if self.direct and isinstance(error, ssl.SSLCertVerificationError):
                        raise RecoveryOffline("Сертификат Recovery не совпадает. Обновите установленный образ") from error
                    if self.direct and not connected and not self.closed:
                        self.wake_watch.wait(max(0, min(0.5, deadline - time.monotonic())))
                    # Ждать повторной доставки обязательно при записи. Оборванное чтение можно повторить.
                    if self.last_response and (args[0] in ("inspect", "efi-inspect")
                                               or (connected and args[0] == "agent-status")):
                        break
            if self.direct:
                where = f"Recovery на {self._expected}:{self.request['port']} не ответил"
                if self.shared is not None:
                    raise RecoveryOffline(where + ". Когда связь вернётся, Recovery подключится к ядру сам")
                raise RecoveryOffline(where + ". Проверьте адрес хоста и загрузку Recovery")
            if self.shared is not None:
                raise RecoveryOffline("Recovery не отвечает. Когда связь вернётся, он подключится к ядру сам")
            raise RecoveryOffline("Recovery не ответил. Проверьте связь с хостом")
        finally:
            if self.closed:
                self._disconnect()
            self.lock.release()

    def run_quiet(self, args: list[str], timeout: float = 120) -> dict[str, Any] | None:
        try:
            return self.run_script(args, timeout)
        except RemoteError:
            return None

    def close(self) -> None:
        """Сеанс живёт между операциями до shutdown."""
