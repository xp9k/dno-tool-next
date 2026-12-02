"""Транспорт брокера в Linux: unix-сокет, клиент опознаётся по SO_PEERCRED."""

from __future__ import annotations

import json
import logging
import os
import socket
import struct
import threading
from collections.abc import Callable
from pathlib import Path

from core import session_user
from core.context import CtxThread
from core.service.broker import MAX_LINE, Broker, Peer, encode, error

log = logging.getLogger(__name__)

DEFAULT_PATH = "/run/dno-tool/broker.sock"
ENDPOINT_ENV = "DNO_BROKER_ENDPOINT"
READ_TIMEOUT = 5.0
# Первый uid обычного пользователя, если /etc/login.defs недоступен.
DEFAULT_UID_MIN = 1000
NOBODY_UIDS = frozenset({65534, 4294967294})


def endpoint_path() -> Path:
    """Путь сокета: переменная окружения (тесты) или каталог службы /run/dno-tool."""
    return Path(os.environ.get(ENDPOINT_ENV, "").strip() or DEFAULT_PATH)


def uid_min() -> int:
    try:
        for line in Path("/etc/login.defs").read_text(encoding="utf-8", errors="replace").splitlines():
            parts = line.split()
            if len(parts) == 2 and parts[0] == "UID_MIN":
                return int(parts[1])
    except (OSError, ValueError):
        pass
    return DEFAULT_UID_MIN


def peer_credentials(conn: socket.socket) -> tuple[int, int, int]:
    """(pid, uid, gid) клиента от ядра ОС."""
    raw = conn.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, struct.calcsize("3i"))
    return struct.unpack("3i", raw)


def resolve_peer(pid: int, uid: int, minimum: int | None = None) -> Peer:
    """Учётная запись клиента: обычные пользователи; root, служебные и несуществующие - отказ."""
    low = uid_min() if minimum is None else minimum
    if uid == 0 or uid in NOBODY_UIDS or uid < low:
        return Peer(None, pid, "Служебным учётным записям доступ к данным пользователя закрыт", uid=uid)
    user = session_user.from_uid(uid)
    if user is None:
        return Peer(None, pid, "Учётная запись не найдена", uid=uid)
    return Peer(user, pid or None, uid=uid)


def claimed_peer(peer: Peer, line: bytes | None, minimum: int | None = None) -> Peer:
    """Клиент с правами root (программа администратора через pkexec или sudo) называет пользователя сеанса полем
    uid запроса: открываются его данные, а токен - администратора (параметры машины можно менять). От остальных
    клиентов поле игнорируется: чужой uid назвать нельзя; служебные и несуществующие учётные записи - отказ."""
    if peer.uid != 0 or not line:
        return peer
    try:
        claimed = json.loads(line).get("uid")
    except (ValueError, AttributeError):
        return peer
    if type(claimed) is not int or claimed <= 0:
        return peer
    named = resolve_peer(peer.pid or 0, claimed, minimum)
    return Peer(named.identity, named.pid, named.denied, admin=not named.denied, uid=claimed)


class PosixBrokerServer:
    """Принимает соединения на unix-сокете и передаёт запросы брокеру."""

    def __init__(self, broker: Broker, path: Path | None = None, *, mode: int = 0o666,
                 peer_of: Callable[[socket.socket], Peer] | None = None) -> None:
        self.broker = broker
        self.path = Path(path) if path is not None else endpoint_path()
        self.mode = mode
        self._peer_of = peer_of or self._real_peer
        self._sock: socket.socket | None = None
        self._thread: threading.Thread | None = None
        self._stopping = threading.Event()

    @staticmethod
    def _real_peer(conn: socket.socket) -> Peer:
        pid, uid, _gid = peer_credentials(conn)
        return resolve_peer(pid, uid)

    def start(self) -> None:
        self.path.parent.mkdir(parents=True, exist_ok=True)
        try:
            self.path.unlink()
        except FileNotFoundError:
            pass
        sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        sock.bind(str(self.path))
        # Доступ закрывается не правами файла, а проверкой клиента: подключиться может любой локальный пользователь.
        os.chmod(self.path, self.mode)
        sock.listen(64)
        self._sock = sock
        self._thread = CtxThread(target=self._serve, name="broker-accept", daemon=True)
        self._thread.start()
        log.info("Брокер службы слушает %s", self.path)

    def stop(self) -> None:
        self._stopping.set()
        sock, self._sock = self._sock, None
        if sock is not None:
            try:
                sock.close()
            except OSError:
                pass
        try:
            self.path.unlink()
        except OSError:
            pass

    def _serve(self) -> None:
        while not self._stopping.is_set():
            sock = self._sock
            if sock is None:
                return
            try:
                conn, _ = sock.accept()
            except OSError:
                return
            CtxThread(target=self._handle, args=(conn,), name="broker-client", daemon=True).start()

    def _handle(self, conn: socket.socket) -> None:
        with conn:
            conn.settimeout(READ_TIMEOUT)
            try:
                peer = self._peer_of(conn)
                line = _read_line(conn)
                peer = claimed_peer(peer, line)
                response = self.broker.handle(peer, line) if line is not None else error(
                    "bad_request", "Запрос не получен")
                conn.sendall(encode(response))
            except (OSError, socket.timeout):
                return
            except Exception:  # noqa: BLE001 - соединение закрывается, служба продолжает работу
                log.exception("Ошибка соединения брокера")


def _read_line(conn: socket.socket) -> bytes | None:
    data = b""
    while b"\n" not in data and len(data) <= MAX_LINE:
        chunk = conn.recv(1024)
        if not chunk:
            break
        data += chunk
    if not data:
        return None
    line = data.split(b"\n", 1)[0]
    # Слишком длинная строка отдаётся целиком: брокер ответит bad_request.
    return line if len(line) <= MAX_LINE else data[:MAX_LINE + 1]
