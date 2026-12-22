"""Экран хоста на порту VNC: одно подключение для системы, DNO Recovery и установщика ISO.

На порту VNC хоста в разное время отвечают kmsvnc системы, консоль DNO Recovery и экран установщика ISO.
Все трое принимают TLS 1.3 с сертификатом ядра и отдают экран без пароля VNC; что сейчас на хосте, видно
по имени экрана в ServerInit (`CONSOLE_DESKTOP`, `INSTALLER_DESKTOP`, иначе система). Сервер без TLS (kmsvnc
прежней версии, x11vnc) отвечает на ClientHello приветствием RFB, рукопожатие обрывается, и ядро
подключается заново без TLS (пароль VNC вводит окно); такой сервер запоминается на PLAIN_TTL, чтобы не
пробовать TLS при каждом подключении.

Ключ экрана хоста выводится из ключа TLS ядра (core/tls_key.py) и iid: ядро ничего не хранит, ключ одного хоста
не открывает другие. После смены ключа ядра экраны, настроенные прежним, ядро не принимают: сервер с паролем
VNC открывается без TLS, остальные - после повторной настройки хоста. Ключ экрана предъявляют kmsvnc (файл от мастера настройки) и установщик ISO (initramfs);
консоль Recovery предъявляет сертификат Recovery.
"""

from __future__ import annotations

import asyncio
import hashlib
import hmac
import socket
import ssl
import struct
import threading
import time
from typing import Any

from cryptography import x509
from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey
from cryptography.x509.oid import NameOID

from core.errors import CoreError
from protocol.recovery import CONSOLE_DESKTOP, INSTALLER_DESKTOP

# Сервер без TLS помнится столько секунд (потом TLS пробуется снова: kmsvnc могли обновить).
PLAIN_TTL = 300.0
CONNECT_TIMEOUT = 6.0
BANNER = 12
# Файлы kmsvnc на хосте: ключ и сертификат экрана, сертификат ядра (кому отдавать экран без пароля).
KMSVNC_KEY = "/etc/kmsvnc/screen.pem"
KMSVNC_TRUST = "/etc/kmsvnc/trusted.pem"
_NOT_BEFORE = (2020, 1, 1)
_MAX_NAME = 4096

_plain: dict[tuple[str, int], float] = {}
_plain_lock = threading.Lock()


def vnc_port(host: dict[str, Any], document: dict[str, Any]) -> int:
    """Порт VNC хоста: свой `vnc_port` или общий из раздела vnc настроек."""
    port = host.get("vnc_port")
    if type(port) is int and 1 <= port <= 65535:
        return port
    section = document.get("vnc") if isinstance(document.get("vnc"), dict) else {}
    port = section.get("port", 5900)
    return port if type(port) is int and 1 <= port <= 65535 else 5900


def host_key(iid: str) -> Ed25519PrivateKey:
    """Ключ экрана хоста (kmsvnc и установщик ISO): из ключа TLS ядра и iid."""
    from core import tls_key

    seed = hmac.new(tls_key.private_key().private_bytes_raw(), b"dno-install-screen\0" + iid.encode("utf-8"),
                    hashlib.sha256).digest()
    return Ed25519PrivateKey.from_private_bytes(seed)


def host_certificate(key: Ed25519PrivateKey) -> x509.Certificate:
    """Самоподписанный сертификат экрана хоста. Имя субъекта своё: доверенные сертификаты экрана Recovery и
    хоста лежат в одном хранилище, а OpenSSL ищет издателя по имени и при одинаковых именах проверял подпись
    не тем сертификатом."""
    import datetime

    name = x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, "dno-tool host screen")])
    raw = key.public_key().public_bytes(serialization.Encoding.Raw, serialization.PublicFormat.Raw)
    utc = datetime.timezone.utc
    return (x509.CertificateBuilder().subject_name(name).issuer_name(name).public_key(key.public_key())
            .serial_number((int.from_bytes(hashlib.sha256(raw).digest()[:16], "big") >> 1) or 1)
            .not_valid_before(datetime.datetime(*_NOT_BEFORE, tzinfo=utc))
            .not_valid_after(datetime.datetime(9999, 12, 31, 23, 59, 59, tzinfo=utc))
            .add_extension(x509.BasicConstraints(ca=False, path_length=None), critical=True)
            .sign(key, algorithm=None))


def _key_pem(iid: str) -> str:
    key = host_key(iid)
    pem = serialization.Encoding.PEM
    return (key.private_bytes(pem, serialization.PrivateFormat.PKCS8, serialization.NoEncryption())
            + host_certificate(key).public_bytes(pem)).decode("ascii")


def installer_files(iid: str) -> dict[str, str]:
    """Ключи экрана для initramfs установщика (install-boot): PEM ключа и сертификата хоста и сертификат ядра."""
    from core import tls_key

    return {"key": _key_pem(iid), "core": tls_key.public_certificate()}


def kmsvnc_files(iid: str) -> dict[str, str]:
    """Файлы kmsvnc хоста: ключ и сертификат экрана (KMSVNC_KEY) и сертификат ядра (KMSVNC_TRUST), PEM."""
    from core import tls_key
    from core.nodes.transport import node_certificate

    core = node_certificate(tls_key.private_key()).public_bytes(serialization.Encoding.PEM).decode("ascii")
    return {KMSVNC_KEY: _key_pem(iid), KMSVNC_TRUST: core}


def context(iid: str = "") -> ssl.SSLContext:
    """Ключ ядра и доверенные сертификаты экрана: Recovery и, если задан iid, экрана этого хоста."""
    from core.hosts.partitions.recovery import _tls_context

    result = _tls_context(direct=True)
    if iid:
        result.load_verify_locations(cadata=host_certificate(host_key(iid)).public_bytes(serialization.Encoding.DER))
    return result


def error_text(error: BaseException) -> str:
    """Причина для журнала запуска и окна повторного подключения."""
    if isinstance(error, ssl.SSLError):
        return ("Ошибка TLS: экран хоста настроен на другой ключ ядра. Настройте хост заново: VNC - мастером "
                "настройки, DNO Recovery - массовой установкой")
    if isinstance(error, ConnectionRefusedError):
        return "Хост отклонил подключение к экрану"
    if isinstance(error, TimeoutError | socket.timeout):
        return "Нет ответа от экрана хоста"
    if isinstance(error, ConnectionResetError | EOFError | asyncio.IncompleteReadError):
        return "Хост закрыл подключение к экрану"
    if isinstance(error, ScreenRefused | CoreError):
        return str(error)
    return f"Ошибка подключения к экрану ({getattr(error, 'errno', None) or error})"


class ScreenRefused(ConnectionError):
    """Экран ответил не по протоколу или потребовал пароль (текст - для окна)."""


def plain_known(address: str, port: int) -> bool:
    """Сервер на этом адресе недавно отвечал без TLS."""
    with _plain_lock:
        until = _plain.get((address, port), 0.0)
        if until and until < time.monotonic():
            _plain.pop((address, port), None)
            return False
        return bool(until)


def _remember(address: str, port: int, plain: bool) -> None:
    with _plain_lock:
        if plain:
            _plain[(address, port)] = time.monotonic() + PLAIN_TTL
        else:
            _plain.pop((address, port), None)


def forget_plain(address: str = "", port: int = 0) -> None:
    """Пробовать TLS сразу: на хосте обновлён сервер экрана или сменился ключ ядра (без адреса - у всех)."""
    with _plain_lock:
        if address:
            _plain.pop((address, port), None)
        else:
            _plain.clear()


def _retry_plain(error: BaseException) -> bool:
    """После такого отказа TLS стоит попробовать без TLS: сервер ответил, но не по TLS или закрыл канал."""
    return isinstance(error, ssl.SSLError | ConnectionResetError | ConnectionAbortedError | EOFError
                      | BrokenPipeError | asyncio.IncompleteReadError | ScreenRefused)


def _check_banner(banner: bytes) -> bytes:
    if len(banner) != BANNER or not banner.startswith(b"RFB "):
        raise ScreenRefused("Экран хоста ответил не по протоколу VNC")
    return banner


def _read_exact(sock: socket.socket, size: int) -> bytes:
    data = bytearray()
    while len(data) < size:
        chunk = sock.recv(size - len(data))
        if not chunk:
            raise EOFError("closed")
        data += chunk
    return bytes(data)


def _open(address: str, port: int, deadline: float, tls: ssl.SSLContext | None) -> tuple[socket.socket, bytes]:
    raw = socket.create_connection((address, port), timeout=max(0.1, deadline - time.monotonic()))
    sock: socket.socket = raw
    try:
        raw.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        if tls is not None:
            sock = tls.wrap_socket(raw)
        sock.settimeout(max(0.1, deadline - time.monotonic()))
        return sock, _check_banner(_read_exact(sock, BANNER))
    except BaseException:
        sock.close()
        raise


def connect(address: str, port: int, iid: str = "", timeout: float = CONNECT_TIMEOUT,
            plain: bool = True) -> tuple[socket.socket, bytes, bool]:
    """Подключиться к экрану: (сокет, прочитанное приветствие RFB, TLS ли). plain=False - только TLS (Recovery,
    установщик). Вызов блокирующий."""
    deadline = time.monotonic() + timeout
    first: BaseException | None = None
    if not (plain and plain_known(address, port)):
        try:
            sock, banner = _open(address, port, deadline, context(iid))
            _remember(address, port, False)
            return sock, banner, True
        except (OSError, EOFError, ScreenRefused) as error:
            if not plain or not _retry_plain(error):
                raise
            first = error
    try:
        sock, banner = _open(address, port, max(deadline, time.monotonic() + 2.0), None)
    except (OSError, EOFError, ScreenRefused) as error:
        raise (first or error) from error
    _remember(address, port, True)
    return sock, banner, False


async def open_stream(address: str, port: int, iid: str = "", timeout: float = CONNECT_TIMEOUT,
                      plain: bool = True) -> tuple[asyncio.StreamReader, asyncio.StreamWriter, bytes, bool]:
    """То же для asyncio: (reader, writer, приветствие RFB, TLS ли)."""

    async def attempt(tls: ssl.SSLContext | None) -> tuple[asyncio.StreamReader, asyncio.StreamWriter, bytes]:
        reader, writer = await asyncio.wait_for(
            asyncio.open_connection(address, port, ssl=tls, server_hostname="" if tls else None), timeout)
        try:
            banner = _check_banner(await asyncio.wait_for(reader.readexactly(BANNER), timeout))
        except BaseException:
            writer.close()
            raise
        return reader, writer, banner

    first: BaseException | None = None
    if not (plain and plain_known(address, port)):
        try:
            reader, writer, banner = await attempt(await asyncio.to_thread(context, iid))
            _remember(address, port, False)
            return reader, writer, banner, True
        except (OSError, EOFError, ScreenRefused, asyncio.IncompleteReadError) as error:
            if not plain or not _retry_plain(error):
                raise
            first = error
    try:
        reader, writer, banner = await attempt(None)
    except (OSError, EOFError, ScreenRefused, asyncio.IncompleteReadError) as error:
        raise (first or error) from error
    _remember(address, port, True)
    return reader, writer, banner, False


def probe(address: str, port: int, iid: str = "", timeout: float = 3.0) -> tuple[str, str]:
    """(причина, имя экрана): причина пустая, если экран ответил по TLS без пароля. Только TLS."""
    try:
        sock, _banner, _tls = connect(address, port, iid, timeout, plain=False)
    except (OSError, EOFError, ScreenRefused) as error:
        return error_text(error), ""
    try:
        sock.sendall(b"RFB 003.008\n")
        count = _read_exact(sock, 1)[0]
        if not count or 1 not in _read_exact(sock, count):
            return "Экран хоста требует пароль VNC", ""
        sock.sendall(b"\x01")
        if _read_exact(sock, 4) != b"\0\0\0\0":
            return "Экран хоста отказал во входе", ""
        sock.sendall(b"\x01")
        init = _read_exact(sock, 24)
        size = struct.unpack(">I", init[20:])[0]
        if size > _MAX_NAME:
            return "Экран хоста ответил не по протоколу VNC", ""
        return "", _read_exact(sock, size).decode("utf-8", "replace")
    except (OSError, EOFError) as error:
        return error_text(error), ""
    finally:
        sock.close()


def stage(desktop: str) -> str:
    """Что показывает экран: recovery (консоль), installer (установщик ISO) или system."""
    if desktop == CONSOLE_DESKTOP:
        return "recovery"
    if desktop == INSTALLER_DESKTOP:
        return "installer"
    return "system"
