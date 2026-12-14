"""Временный TLS-канал одного хоста. Повторный запрос с тем же id получает сохранённый ответ."""

from __future__ import annotations

import base64
import contextlib
import datetime
import errno
import hashlib
import hmac
import ipaddress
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

from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey

from core.hosts.clone.remote import RemoteError
from cryptography import x509
from cryptography.x509.oid import NameOID

from core.nodes.transport import load_node_tls
from core.setup import recovery_image, recovery_keys
from protocol.recovery import SCREEN_PORT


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
    context = load_node_tls(config, recovery_keys.private_key())
    context.load_verify_locations(cadata=base64.b64decode(recovery_image.AGENT_CERT_DER, validate=True))
    context.verify_mode = ssl.CERT_REQUIRED
    return context


INSTALL_NOT_BEFORE = datetime.datetime(2020, 1, 1, tzinfo=datetime.timezone.utc)
INSTALL_NOT_AFTER = datetime.datetime(9999, 12, 31, 23, 59, 59, tzinfo=datetime.timezone.utc)


def install_screen_key(iid: str) -> Ed25519PrivateKey:
    """Ключ экрана установщика хоста: выводится из ключа ядра для Recovery и iid, поэтому ядро ничего не
    хранит и после перезапуска узнаёт экран той же установки. Ключ одного хоста не открывает другие."""
    seed = hmac.new(recovery_keys.private_key().private_bytes_raw(), b"dno-install-screen\0" + iid.encode("utf-8"),
                    hashlib.sha256).digest()
    return Ed25519PrivateKey.from_private_bytes(seed)


def install_screen_certificate(key: Ed25519PrivateKey) -> x509.Certificate:
    """Самоподписанный сертификат экрана установщика. Имя субъекта своё: доверенные сертификаты экрана
    Recovery и установщика лежат в одном хранилище, а OpenSSL ищет издателя по имени и при одинаковых
    именах проверял подпись не тем сертификатом."""
    name = x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, "dno-tool installer screen")])
    raw = key.public_key().public_bytes(serialization.Encoding.Raw, serialization.PublicFormat.Raw)
    return (x509.CertificateBuilder().subject_name(name).issuer_name(name).public_key(key.public_key())
            .serial_number((int.from_bytes(hashlib.sha256(raw).digest()[:16], "big") >> 1) or 1)
            .not_valid_before(INSTALL_NOT_BEFORE).not_valid_after(INSTALL_NOT_AFTER)
            .add_extension(x509.BasicConstraints(ca=False, path_length=None), critical=True)
            .sign(key, algorithm=None))


def install_screen_files(iid: str) -> dict[str, str]:
    """Ключи экрана для initramfs установщика (install-boot): PEM ключа и сертификата хоста и сертификат ядра."""
    key = install_screen_key(iid)
    pem = serialization.Encoding.PEM
    text = (key.private_bytes(pem, serialization.PrivateFormat.PKCS8, serialization.NoEncryption())
            + install_screen_certificate(key).public_bytes(pem)).decode("ascii")
    return {"key": text, "core": recovery_keys.public_certificate()}


def screen_tls(iid: str = "") -> ssl.SSLContext:
    """Ключ ядра и доверенные сертификаты экрана: Recovery и, если задан iid, установщика этого хоста."""
    context = _tls_context(direct=True)
    if iid:
        der = install_screen_certificate(install_screen_key(iid)).public_bytes(serialization.Encoding.DER)
        context.load_verify_locations(cadata=der)
    return context


def screen_error(error: OSError) -> str:
    """Причина для журнала запуска и окна повторного подключения."""
    if isinstance(error, ssl.SSLError):
        return "Ошибка TLS, проверьте версию Recovery и ключи"
    if isinstance(error, ConnectionRefusedError):
        return "Хост отклонил подключение к службе экрана"
    if isinstance(error, TimeoutError):
        return "Нет ответа от службы экрана"
    if isinstance(error, ConnectionResetError):
        return "Хост сбросил подключение к экрану"
    return f"Ошибка подключения к экрану ({error.errno})"


def screen_status(address: str, iid: str = "") -> str:
    """Пустая строка означает готовность RFB внутри защищённого канала."""
    try:
        with socket.create_connection((address, SCREEN_PORT), timeout=3) as raw:
            with screen_tls(iid).wrap_socket(raw) as sock:
                with sock.makefile("rb") as stream:
                    if stream.read(4) == b"RFB ":
                        return ""
                    return "Канал Recovery открыт, экран ещё не готов"
    except OSError as error:
        return screen_error(error)


class RecoveryOffline(RemoteError):
    """Прежнее соединение не отвечает. Можно подключиться повторно через F3."""


class RecoveryLink:
    """Прямое соединение к Recovery, обратное через F3 или входящее через общий слушатель ядра.

    shared - постоянный слушатель ядра (recovery_server.RecoveryListener): своего порта нет, соединения хоста
    (первое и повторные после обрыва) слушатель отдаёт сюда (offer) уже проверенными по TLS и сопоставленными
    с хостом."""

    def __init__(self, address: str, op: str, *, host: str, port: int = 0, direct: bool = False,
                 shared: Any = None) -> None:
        self.direct = direct
        self.shared = None if direct else shared
        self._offers: queue.Queue[tuple[Any, Any, str] | None] = queue.Queue()
        self.context = _tls_context(direct)
        self._expected = socket.gethostbyname(host)
        # Текущий адрес хоста из списка хостов: правка адреса действует на следующей попытке связи.
        self.locate: Callable[[], str] | None = None
        self.listener: socket.socket | None = None
        self.started = time.time()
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
        self.saved_at = 0.0
        # boot_id системы до перезагрузки в Recovery: тот же хост по SSH с другим boot_id загрузил систему.
        self.boot_before = ""
        self.machine_before = ""

    def resume_secret(self, boot_id: str) -> str:
        """Только для закрытого поля хранилища. Очередь команд не сохраняется."""
        return json.dumps(dict(peer=self.request["peer"], port=self.request["port"], host=self._expected,
                               direct=self.direct, shared=self.shared is not None,
                               build=recovery_keys.public_certificate(), boot_id=boot_id,
                               seen=self.last_response or self.started, boot_before=self.boot_before, machine_before=self.machine_before))

    @classmethod
    def resume(cls, secret: str, op: str, *, current_host: str = "", shared: Any = None) -> tuple[RecoveryLink, str]:
        data = json.loads(secret)
        address = ipaddress.IPv4Address(data["peer"])
        if address.is_unspecified or address.is_multicast or not 1024 <= data["port"] <= 65535:
            raise ValueError("Неверный адрес Recovery")
        direct = data.get("direct") is True
        pending = direct and data["boot_id"] == ""
        if (not isinstance(data["boot_id"], str) or not (data["boot_id"] or pending)
                or not 0 <= time.time() - data["seen"] < (600 if pending else 1800)):
            raise ValueError("Истёк срок ожидания Recovery")
        if data.get("build") != recovery_keys.public_certificate():
            raise ValueError("Ключи Recovery изменились")
        host = current_host if direct and current_host else str(ipaddress.IPv4Address(data["host"]))
        if data.get("shared") is True and shared is not None and shared.running:
            link = cls(str(address), op, port=shared.port, host=host, shared=shared)
        else:
            link = cls(local_address(host) if direct else str(address), op, port=data["port"], host=host, direct=direct)
        link.started = data["seen"]
        before = data.get("boot_before")
        link.boot_before = before if isinstance(before, str) else ""
        machine = data.get("machine_before")
        link.machine_before = machine if isinstance(machine, str) else ""
        return link, data["boot_id"]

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

    def _take_offer(self, deadline: float) -> None:
        """Ждём соединение хоста от общего слушателя; из нескольких берётся последнее."""
        while not self.closed:
            left = deadline - time.monotonic()
            if left <= 0:
                raise TimeoutError("Recovery не подключился")
            try:
                item = self._offers.get(timeout=min(1.0, left))
            except queue.Empty:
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
            return
        raise OSError("Сеанс Recovery закрыт")

    def _open(self, deadline: float) -> None:
        if self.shared is not None:
            self._take_offer(deadline)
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
                raise RecoveryOffline("Сеанс Recovery сменился. Подключитесь заново через F3")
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
                raise RecoveryOffline(f"Recovery на {self._expected}:{self.request['port']} не ответил. "
                                      "Проверьте адрес хоста и загрузку Recovery или используйте F3.")
            if self.shared is not None:
                raise RecoveryOffline("Recovery не отвечает. Когда связь вернётся, он подключится к ядру сам")
            raise RecoveryOffline("Recovery не ответил. Проверьте связь или подключитесь заново через F3")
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
