"""Поток одного раздела в уже проверенном сеансе Recovery."""

from __future__ import annotations

import json
import secrets
import time
from typing import Any

from .remote import CloneConnection, RemoteError, ScriptChannel


class RecoveryConnection(CloneConnection):
    def __init__(self, session: Any) -> None:
        self.link = session.link
        self.boot_id = session.boot_id

    def open(self) -> None:
        status = self.link.run_script(["agent-status"], timeout=10)
        if status.get("boot_id") != self.boot_id:
            raise RemoteError("Сеанс Recovery сменился. Подключитесь заново")
        if not status.get("image_stream"):
            raise RemoteError("Для работы с образами обновите DNO Recovery и загрузите его заново")

    def alive(self) -> bool:
        return not self.link.closed

    def install(self) -> None:
        pass

    def close(self) -> None:
        # Сеансом владеет редактор разделов.
        pass

    def run_script(self, args: list[str], timeout: float = 600) -> dict[str, Any]:
        return self.link.run_script(args, timeout)

    def run_quiet(self, args: list[str], timeout: float = 120) -> dict[str, Any] | None:
        return self.link.run_quiet(args, timeout)

    def channel(self, args: list[str], data_out: bool = False, name: str = "") -> ScriptChannel:
        return ImageChannel(self, args, data_out, name)


class ImageChannel(ScriptChannel):
    """Между командой и ответом TLS-канал занят блоками и недоступен для опроса."""

    def __init__(self, connection: RecoveryConnection, args: list[str], data_out: bool, name: str) -> None:
        super().__init__(connection, args, data_out, name)
        self.link = connection.link
        self.identifier = secrets.token_hex(16)
        self.locked = False
        self.exit_code: int | None = None

    def start(self) -> ImageChannel:
        if not self.link.lock.acquire(timeout=10):
            raise RemoteError("Recovery занят")
        self.locked = True
        try:
            if self.link.closed or not self.link.sock:
                raise OSError("Сеанс Recovery прерван")
            self.link.sock.settimeout(180)
            request = dict(id=self.identifier, args=self.args)
            self.link.sock.sendall(json.dumps(request).encode() + b"\n")
            reply = self.link._read()
            if not reply.get("stream"):
                raise OSError(reply.get("error") or "Recovery не открыл поток")
            self.ready = True
            self.started_at = self.last_send = time.monotonic()
            return self
        except (OSError, ValueError) as error:
            self.close()
            raise RemoteError(str(error)) from error

    def close(self) -> None:
        if self.locked:
            try:
                if self.exit_code is None or self.link.closed:
                    self.link._disconnect()
            finally:
                self.locked = False
                self.link.lock.release()

    def _block(self, size: int) -> bytes:
        if size > 1048576:
            raise OSError("Слишком большой блок образа")
        data = self.link.reader.read(size)
        if len(data) != size:
            raise OSError("Оборван поток образа")
        return data

    def _finish(self) -> None:
        reply = self.link._read()
        if reply.get("id") != self.identifier or "result" not in reply:
            raise OSError(reply.get("error") or "Неверный ответ Recovery")
        result = reply["result"]
        self.out.extend(result["out"].encode())
        self.err.extend(result["err"].encode())
        self._lines(final=True)
        self.exit_code = int(result["code"])
        self.link.last_response = time.time()
        self.close()

    def poll(self) -> bool:
        if not self.data_out or self.buffer or self.exited():
            return False
        try:
            size = int.from_bytes(self._block(4), "big")
            if size:
                self.err.extend(self._block(int.from_bytes(self._block(4), "big")))
                self._lines()
                self.buffer.extend(self._block(size))
            else:
                self._finish()
            return True
        except (OSError, ValueError, KeyError) as error:
            raise RemoteError(str(error)) from error

    def pump_send(self) -> bool:
        if self.input_closed or self.data_out:
            return False
        moved = False
        try:
            while self.pending:
                data = self.pending.popleft()
                self.link.sock.sendall(len(data).to_bytes(4, "big") + data)
                self.pending_bytes -= len(data)
                self.sent += len(data)
                self.last_send = time.monotonic()
                moved = True
            if self.closing:
                self.link.sock.sendall(bytes(4))
                self.input_closed = True
                self.link.sock.settimeout(600)
                self._finish()
                moved = True
            return moved
        except (OSError, ValueError, KeyError) as error:
            raise RemoteError(str(error)) from error

    def data_eof(self) -> bool:
        return self.exited() and not self.buffer

    def exited(self) -> bool:
        return self.exit_code is not None

    def code(self) -> int:
        return -1 if self.exit_code is None else self.exit_code
