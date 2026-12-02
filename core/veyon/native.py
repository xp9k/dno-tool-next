"""Прямое подключение к Veyon Server хоста (без WebAPI и veyon-cli).

После рукопожатия (`core/veyon/rfb_bridge.py`) соединение - обычный RFB, в который сервер
вставляет сообщения 41 (`core/veyon/protocol.py`). Так работают три вещи:

- функция (блокировка, сообщение и т. п.): короткое соединение, FeatureMessage и Ping
  следом; сервер обрабатывает сообщения клиента по порядку и отвечает на Ping после
  функции, ответ на Ping - подтверждение. Кадры не запрашиваются;
- миниатюры: сокет после рукопожатия передаётся RFB-клиенту миниатюр
  (`RfbSession.adopt_authenticated_socket`), сообщения 41 он пропускает;
- окно VNC программы: ядро выполняет рукопожатие и отдаёт окну обычный вход RFB 3.8
  без пароля и ServerInit сервера, дальше байты идут как есть (поток клиента -
  через `RfbClientFilter`: прокси Veyon закрывает соединение на чужих сообщениях).
"""

from __future__ import annotations

import asyncio
import contextlib
import socket
import struct
import time
from typing import Any, NamedTuple

from core.veyon import protocol
from core.veyon.rfb_bridge import (RfbClientFilter, VeyonRFBError, VeyonRFBHandshake, recv_exactly,
                                   recv_variant_message)

FEATURE_TIMEOUT_SEC = 15.0
CONNECT_TIMEOUT_SEC = 5.0
# Окно подтверждения доступа на хосте (если правила Veyon его требуют) ждёт человека не дольше
# этого; обычный вход по ключу занимает доли секунды.
WINDOW_ACCESS_TIMEOUT_SEC = 15.0
CHUNK = 65536


class VeyonKey(NamedTuple):
    """Закрытый ключ Veyon: имя (каталог ключа) и PEM."""

    name: str
    data: str


class VeyonFeatureUnconfirmed(VeyonRFBError):
    """Функция отправлена, но сервер не подтвердил её: повторять её нельзя."""


def handshake(host: str, port: int, key: VeyonKey, *, username: str = "", connect_timeout: float = CONNECT_TIMEOUT_SEC,
              access_timeout: float = WINDOW_ACCESS_TIMEOUT_SEC) -> tuple[socket.socket, bytes]:
    """Рукопожатие Veyon: (сокет в состоянии RFB, сырой ServerInit)."""
    return window_handshake(host, port, key, username=username, connect_timeout=connect_timeout,
                            access_timeout=access_timeout).connect()


def window_handshake(host: str, port: int, key: VeyonKey, *, username: str = "",
                     connect_timeout: float = CONNECT_TIMEOUT_SEC,
                     access_timeout: float = WINDOW_ACCESS_TIMEOUT_SEC) -> VeyonRFBHandshake:
    """Рукопожатие Veyon, которое ещё не начато: `connect()` выполняет его, `cancel()` прерывает."""
    return VeyonRFBHandshake(host=host, port=port, key_data=key.data, key_name=key.name, username=username,
                             connect_timeout=connect_timeout, access_control_timeout=access_timeout)


def configure_keepalive(sock: socket.socket) -> None:
    """Keepalive TCP для долгого соединения окна: пропавший хост (питание, сеть) обнаруживается
    за секунды, а не держит туннель и окно со старым кадром бесконечно."""
    with contextlib.suppress(OSError):
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_KEEPALIVE, 1)
    with contextlib.suppress(OSError, ValueError):
        ioctl = getattr(socket, "SIO_KEEPALIVE_VALS", None)
        if ioctl is not None:
            sock.ioctl(ioctl, (1, 5000, 3000))
    for name, value in (("TCP_KEEPIDLE", 5), ("TCP_KEEPINTVL", 3), ("TCP_KEEPCNT", 3)):
        option = getattr(socket, name, None)
        if option is not None:
            with contextlib.suppress(OSError):
                sock.setsockopt(socket.IPPROTO_TCP, option, value)


def _close(sock: socket.socket) -> None:
    with contextlib.suppress(OSError):
        sock.shutdown(socket.SHUT_RDWR)
    with contextlib.suppress(OSError):
        sock.close()


def run_feature(host: str, port: int, key: VeyonKey, message: protocol.FeatureMessage, *, username: str = "",
                timeout: float | None = None) -> None:
    """Выполнить функцию на хосте и дождаться подтверждения.

    Ошибки до отправки - исключения `rfb_bridge` (функция не выполнена), после отправки -
    `VeyonFeatureUnconfirmed` (функция могла выполниться).
    """
    timeout = FEATURE_TIMEOUT_SEC if timeout is None else timeout
    deadline = time.monotonic() + timeout
    sock, _ = handshake(host, port, key, username=username, connect_timeout=min(CONNECT_TIMEOUT_SEC, timeout),
                        access_timeout=timeout)
    try:
        try:
            sock.settimeout(max(0.1, deadline - time.monotonic()))
            sock.sendall(message.encode() + protocol.ping().encode())
        except OSError as error:
            raise VeyonRFBError(f"send failed: {error}") from None
        try:
            _await_ping_reply(sock, deadline)
        except (VeyonRFBError, OSError, protocol.VeyonProtocolError) as error:
            raise VeyonFeatureUnconfirmed(str(error) or type(error).__name__) from None
    finally:
        _close(sock)


def _await_ping_reply(sock: socket.socket, deadline: float) -> None:
    """Читать сообщения сервера до ответа на Ping (кадров клиент не запрашивал)."""
    while True:
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise VeyonRFBError("no confirmation from Veyon Server")
        sock.settimeout(remaining)
        kind = recv_exactly(sock, 1)[0]
        if kind == protocol.FEATURE_MESSAGE_TYPE:
            if protocol.is_ping_reply(protocol.FeatureMessage.decode(recv_variant_message(sock))):
                return
        elif kind == 2:  # Bell
            continue
        elif kind == 3:  # ServerCutText: 3 байта выравнивания и длина
            size = abs(struct.unpack(">xxxi", recv_exactly(sock, 7))[0])
            if size > protocol.MAX_MESSAGE:
                raise VeyonRFBError("clipboard message too large")
            while size:
                size -= len(recv_exactly(sock, min(size, CHUNK)))
        else:
            raise VeyonRFBError(f"unexpected server message {kind}")


# --- Окно VNC программы ------------------------------------------------------------------


async def _receive_bytes(ws: Any) -> bytes | None:
    """Следующее двоичное сообщение WebSocket (starlette); None - отключение."""
    while True:
        message = await ws.receive()
        if message["type"] == "websocket.disconnect":
            return None
        data = message.get("bytes")
        if data:
            return data


async def serve_window(ws: Any, sock: socket.socket, server_init: bytes) -> bool:
    """Поток окна VNC к Veyon Server после рукопожатия; True - соединение закрыл сервер.

    Окно ведёт обычный вход RFB 3.8: ядро предлагает тип безопасности None и отдаёт
    ServerInit сервера, затем передаёт байты в обе стороны.
    """
    pending = bytearray()

    async def take(size: int) -> bytes | None:
        while len(pending) < size:
            data = await _receive_bytes(ws)
            if data is None:
                return None
            pending.extend(data)
        out = bytes(pending[:size])
        del pending[:size]
        return out

    await ws.send_bytes(b"RFB 003.008\n")
    if await take(12) is None:
        return False
    await ws.send_bytes(bytes([1, 1]))  # один тип безопасности: None
    if await take(1) is None:
        return False
    await ws.send_bytes(struct.pack(">I", 0))
    if await take(1) is None:  # ClientInit; сервер уже получил свой при рукопожатии
        return False
    await ws.send_bytes(server_init)

    configure_keepalive(sock)
    sock.setblocking(False)
    reader, writer = await asyncio.open_connection(sock=sock)
    client_filter = RfbClientFilter()

    async def upstream() -> None:
        data = bytes(pending)
        pending.clear()
        while True:
            allowed = client_filter.feed(data) if data else b""
            if allowed:
                writer.write(allowed)
                await writer.drain()
            data = await _receive_bytes(ws)
            if data is None:
                return

    async def downstream() -> None:
        while data := await reader.read(CHUNK):
            await ws.send_bytes(data)

    tasks = [asyncio.ensure_future(upstream()), asyncio.ensure_future(downstream())]
    try:
        done, _ = await asyncio.wait(tasks, return_when=asyncio.FIRST_COMPLETED)
    finally:
        for task in tasks:
            if not task.done():
                task.cancel()
        await asyncio.gather(*tasks, return_exceptions=True)
        writer.close()
        with contextlib.suppress(Exception):
            await writer.wait_closed()
    for task in done:
        error = task.exception()
        if error is not None and not isinstance(error, (ConnectionError, OSError)):
            raise error
    return tasks[1] in done
