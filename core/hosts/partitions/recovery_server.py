"""Постоянный приём подключений DNO Recovery на машине ядра.

Recovery, загруженный на хосте вручную (меню UEFI, флешка), сам подключается к ядру по адресу из профиля
(recovery.conf, раздел [core]) и повторяет попытки, пока ядро не ответит. Ядро слушает `recovery.listen_port`
(по умолчанию 8810, машинный раздел `[recovery]`), обе стороны проверяют друг друга по TLS 1.3 (ключ TLS ядра
и ключ среды Recovery), первая команда - `agent-status`. Дальше соединение получает:
- сеанс оператора, который ждёт этот хост на общем порту («Обратное подключение», его повтор после обрыва);
- иначе - ручной сеанс (`PartitionService.accept_manual`): хост с консоли пользуется ядром как хранилищем
  образов и ISO (восстановление, установка системы), списка хостов ядра он не касается.
Отказ (приём выключен, сбой) - команда `core-refuse` с причиной: консоль показывает её и повторяет позже.

Слушатель один на машину: у системного runtime (у tenant его нет).
"""

from __future__ import annotations

import base64
import json
import logging
import secrets
import socket
import ssl
import threading
from dataclasses import dataclass
from typing import Any, Callable

from core.context import CtxThread
from core.net.port_owner import ACCESS_DENIED, ADDRESS_IN_USE, port_owner, suggested_port
from core.setup import recovery_keys

log = logging.getLogger(__name__)

STATE_EVENT = "partitions.recovery_server"
SECTION = "recovery"
# Одновременных рукопожатий: остальные подключения закрываются сразу (Recovery повторит).
MAX_PENDING = 16
HANDSHAKE_TIMEOUT = 15


class Refused(Exception):
    """Хост не принят: причина уходит на консоль хоста (core-refuse)."""


@dataclass
class ListenerConfig:
    enabled: bool = True
    port: int = recovery_keys.DEFAULT_PORT


def console_password(document: dict[str, Any]) -> str:
    """Хэш пароля консоли Recovery, загруженного вручную (пусто - без пароля): уходит в recovery.conf хостов."""
    from core.secrets import is_password_hash

    section = document.get(SECTION) if isinstance(document.get(SECTION), dict) else {}
    value = section.get("console_password", "")
    return value if is_password_hash(value) else ""


def load_config(document: dict[str, Any]) -> ListenerConfig:
    section = document.get(SECTION) if isinstance(document.get(SECTION), dict) else {}
    enabled = section.get("listen_enabled", True)
    port = section.get("listen_port", recovery_keys.DEFAULT_PORT)
    return ListenerConfig(enabled if isinstance(enabled, bool) else True,
                          port if type(port) is int and 1 <= port <= 65535 else recovery_keys.DEFAULT_PORT)


class RecoveryListener:
    """Сокет приёма на 0.0.0.0:listen_port и рукопожатия в своих потоках."""

    def __init__(self, settings: Callable[[], dict[str, Any]],
                 accept: Callable[[dict[str, Any], str, Any, Any], None],
                 publish: Callable[[str, dict], Any] | None = None) -> None:
        """accept(status, peer, sock, reader) отдаёт соединение сеансу или бросает Refused."""
        self._settings = settings
        self._accept = accept
        self._publish = publish or (lambda _kind, _data: None)
        self._lock = threading.RLock()
        self._server: socket.socket | None = None
        self._thread: threading.Thread | None = None
        self._stop = threading.Event()
        self._pending = threading.BoundedSemaphore(MAX_PENDING)
        self._port = 0
        self._error = ""
        self._conflict: dict[str, Any] | None = None
        # Порты других серверов ядра (веб, ноды, агенты): их нельзя предлагать.
        self.avoid_ports: Callable[[], set[int]] = set
        self.context_factory: Callable[[], ssl.SSLContext] | None = None
        # Отпечаток ключа TLS ядра, с которым запущен приём: другой ключ - перезапуск.
        self._key = ""

    def config(self) -> ListenerConfig:
        return load_config(self._settings())

    @property
    def running(self) -> bool:
        thread = self._thread
        return self._server is not None and thread is not None and thread.is_alive()

    @property
    def port(self) -> int:
        return self._port if self.running else 0

    def status(self) -> dict[str, Any]:
        cfg = self.config()
        return {"enabled": cfg.enabled, "listen_port": cfg.port, "running": self.running, "port": self.port,
                "error": self._error, "conflict": self._conflict,
                "suggested_port": suggested_port(self._conflict, self.avoid_ports())}

    def _changed(self) -> None:
        try:
            self._publish(STATE_EVENT, self.status())
        except Exception:  # noqa: BLE001 - событие не должно ломать запуск
            log.exception("Событие слушателя Recovery")

    def _context(self) -> ssl.SSLContext:
        if self.context_factory is not None:
            return self.context_factory()
        from core.hosts.partitions.recovery import _tls_context

        return _tls_context(direct=False)

    def _key_fingerprint(self) -> str:
        from core import tls_key

        if self.context_factory is not None:
            return ""
        try:
            return tls_key.current().fingerprint()
        except tls_key.TlsKeyError:
            return ""

    def start(self) -> bool:
        with self._lock:
            if self.running:
                return True
            cfg = self.config()
            self._error, self._conflict = "", None
            if not cfg.enabled:
                self._changed()
                return False
            try:
                self._key = self._key_fingerprint()
                context = self._context()
            except Exception as error:  # noqa: BLE001 - нет ключей Recovery в сборке
                self._error = f"Нет ключей DNO Recovery: {error}"
                log.warning("Слушатель Recovery: %s", self._error)
                self._changed()
                return False
            try:
                server = socket.create_server(("0.0.0.0", cfg.port), backlog=16)
            except OSError as error:
                code = getattr(error, "winerror", None) or error.errno
                self._error = f"Не удалось открыть порт {cfg.port}: {error.strerror or error}"
                if code in ADDRESS_IN_USE:
                    owner = port_owner(cfg.port) or {"text": "неизвестная программа"}
                    self._error = f"Порт {cfg.port} занят: {owner.get('text') or 'неизвестная программа'}."
                    self._conflict = {**owner, "port": cfg.port}
                elif code in ACCESS_DENIED:
                    self._error = f"Порт {cfg.port} недоступен (зарезервирован системой или нет прав)"
                log.error("Слушатель Recovery: %s", self._error)
                self._changed()
                return False
            server.settimeout(1)
            self._stop.clear()
            self._server, self._port = server, cfg.port
            self._thread = CtxThread(target=self._serve, args=(server, context), name="recovery-listen", daemon=True)
            self._thread.start()
            log.info("Приём подключений DNO Recovery на порту %s", cfg.port)
        self._changed()
        return True

    def stop(self) -> None:
        with self._lock:
            server, thread = self._server, self._thread
            self._stop.set()
            self._server = None
            if server is not None:
                server.close()
        if thread is not None and thread is not threading.current_thread():
            thread.join(5)
        if server is not None:
            log.info("Приём подключений DNO Recovery остановлен")
            self._changed()

    def restart(self) -> bool:
        self.stop()
        return self.start()

    def apply_settings(self) -> None:
        """Смена раздела [recovery] или ключа TLS ядра: слушатель перезапускается, если они изменились."""
        cfg = self.config()
        if cfg.enabled and self.running and cfg.port == self._port and self._key_fingerprint() == self._key:
            return
        if not cfg.enabled and not self.running:
            if self._error or self._conflict:
                self._error, self._conflict = "", None
                self._changed()
            return
        CtxThread(target=self.restart, name="recovery-listen-restart", daemon=True).start()

    def _serve(self, server: socket.socket, context: ssl.SSLContext) -> None:
        while not self._stop.is_set():
            try:
                raw, peer = server.accept()
            except socket.timeout:
                continue
            except OSError:
                if not self._stop.is_set():
                    log.exception("Слушатель Recovery: сбой приёма")
                break
            if not self._pending.acquire(blocking=False):
                raw.close()
                continue
            CtxThread(target=self._handshake, args=(raw, peer[0], context), name="recovery-accept",
                      daemon=True).start()
        with self._lock:
            if self._server is server:
                self._server = None
                self._error = "Приём подключений DNO Recovery остановился"
        self._changed()

    def _handshake(self, raw: socket.socket, peer: str, context: ssl.SSLContext) -> None:
        sock: ssl.SSLSocket | None = None
        reader: Any = None
        handed = False
        try:
            raw.settimeout(HANDSHAKE_TIMEOUT)
            sock = context.wrap_socket(raw, server_side=True)
            reader = sock.makefile("rb")
            identifier = secrets.token_hex(16)
            sock.sendall(json.dumps(dict(id=identifier, args=["agent-status"])).encode() + b"\n")
            line = reader.readline(1024 * 1024)
            data = json.loads(line) if line.endswith(b"\n") else None
            if not isinstance(data, dict) or data.get("id") != identifier or not isinstance(data.get("result"), dict):
                raise ValueError("Неверный ответ Recovery")
            status = data["result"]
            agent = status.get("agent")
            if not status.get("boot_id") or not isinstance(agent, dict) or agent.get("method") != "recovery":
                raise ValueError("Подключился не DNO Recovery")
            try:
                self._accept(status, peer, sock, reader)
                handed = True
            except Refused as error:
                log.info("Recovery с %s не принят: %s", peer, error)
                self._refuse(sock, reader, str(error))
        except (OSError, ValueError, ssl.SSLError) as error:
            log.info("Подключение Recovery с %s отклонено: %s", peer, error)
        except Exception:  # noqa: BLE001 - поток рукопожатия не должен падать молча
            log.exception("Подключение Recovery с %s", peer)
        finally:
            self._pending.release()
            if not handed:
                for item in (reader, sock):
                    if item is not None:
                        try:
                            item.close()
                        except OSError:
                            pass
                if sock is None:
                    raw.close()

    @staticmethod
    def _refuse(sock: ssl.SSLSocket, reader: Any, reason: str) -> None:
        payload = base64.b64encode(json.dumps({"reason": reason}, ensure_ascii=False).encode("utf-8")).decode("ascii")
        try:
            sock.settimeout(5)
            sock.sendall(json.dumps(dict(id=secrets.token_hex(16), args=["core-refuse", payload])).encode() + b"\n")
            reader.readline(64 * 1024)
        except OSError:
            pass
