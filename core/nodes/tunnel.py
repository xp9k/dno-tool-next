"""Туннель потока RFB окна VNC к хосту ноды.

Цепочка: окно VNC программы - WebSocket ядра оператора `/hosts/{ref}/vnc/tunnel` -
WebSocket сервера ноды `/api/node/vnc/{iid}/tunnel` (TLS с закреплённым сертификатом,
токен сессии ноды) - TCP сервера VNC хоста. Двоичные сообщения - куски потока RFB как
есть, протокол VNC (вход, кадры, ввод) ведёт само окно.

Отказ до начала потока сторона, которая его заметила, сообщает закрытием WebSocket с
кодом 4xxx и причиной (текст для человека); ядро оператора пересылает причину ноды окну.
"""

from __future__ import annotations

import asyncio
from typing import Any

CLOSE_UNAUTHORIZED = 4401
CLOSE_FORBIDDEN = 4403
CLOSE_NOT_FOUND = 4404
CLOSE_UNAVAILABLE = 4503
# Размер куска чтения из TCP; сообщение WebSocket не больше него.
CHUNK = 65536
# Сообщение от ноды больше этого - нарушение протокола.
MAX_MESSAGE = 1 << 20
CONNECT_TIMEOUT_SEC = 10.0
# Сервер VNC говорит первым (версия RFB): столько ядро оператора ждёт первое сообщение ноды.
FIRST_MESSAGE_TIMEOUT_SEC = 30.0


class TunnelRefused(Exception):
    """Нода закрыла туннель до начала потока: код закрытия и причина."""

    def __init__(self, code: int, reason: str) -> None:
        super().__init__(reason)
        self.code = code
        self.reason = reason


def close_reason(text: str, limit: int = 123) -> str:
    """Причина закрытия WebSocket: не длиннее 123 байт UTF-8 (предел протокола)."""
    data = text.encode("utf-8")
    if len(data) <= limit:
        return text
    return data[:limit - 3].decode("utf-8", "ignore") + "..."


def close_code(code: int | None) -> int:
    """Код закрытия для окна: свой код приложения (4000..4999) как есть, иначе 4503."""
    return code if isinstance(code, int) and 4000 <= code <= 4999 else CLOSE_UNAVAILABLE


async def _first_done(*coros: Any) -> int:
    """Выполнять до завершения первой; номер завершившейся, остальные отменяются."""
    tasks = [asyncio.ensure_future(coro) for coro in coros]
    try:
        done, _ = await asyncio.wait(tasks, return_when=asyncio.FIRST_COMPLETED)
    finally:
        for task in tasks:
            if not task.done():
                task.cancel()
        await asyncio.gather(*tasks, return_exceptions=True)
    return next(index for index, task in enumerate(tasks) if task in done)


async def _receive_bytes(ws: Any) -> bytes | None:
    """Следующее двоичное сообщение WebSocket (starlette); None - отключение."""
    while True:
        message = await ws.receive()
        if message["type"] == "websocket.disconnect":
            return None
        data = message.get("bytes")
        if data:
            return data


async def relay_tcp(ws: Any, reader: asyncio.StreamReader, writer: asyncio.StreamWriter) -> bool:
    """Поток между WebSocket (starlette) и TCP до закрытия любой стороны; True - закрыл TCP."""

    async def upstream() -> None:
        while (data := await _receive_bytes(ws)) is not None:
            writer.write(data)
            await writer.drain()

    async def downstream() -> None:
        while data := await reader.read(CHUNK):
            await ws.send_bytes(data)

    return await _first_done(upstream(), downstream()) == 1


async def relay_ws(ws: Any, node: Any) -> bool:
    """Поток между WebSocket окна (starlette) и WebSocket ноды (websockets); True - закрыла нода."""

    async def upstream() -> None:
        while (data := await _receive_bytes(ws)) is not None:
            await node.send(data)

    async def downstream() -> None:
        async for data in node:
            if isinstance(data, bytes):
                await ws.send_bytes(data)

    return await _first_done(upstream(), downstream()) == 1
