"""Брокер службы: клиент без прав администратора получает доступ к своему runtime.

Клиент подключается к локальной точке службы (Linux: unix-сокет, Windows: именованный канал) и
отправляет строку JSON; служба узнаёт, кто это, средствами ОС (SO_PEERCRED, имперсонация клиента
канала), открывает или находит runtime этого пользователя и отвечает строкой JSON. Заголовкам и
полям запроса о личности не верят: PID и пользователь берутся только от ОС.

Протокол версии 1 (строка UTF-8 до 4 КиБ, одно соединение - один запрос):

    {"v": 1, "op": "connect"}   - открыть или найти runtime; идемпотентно, клиент повторяет, пока
                                  state = "starting" (retry_ms)
    {"v": 1, "op": "status"}    - состояние без открытия runtime
    {"v": 1, "op": "release"}   - клиент закрывается (runtime выгрузится по простою)

Ответ: {"v": 1, "ok": true, "state": "starting" | "ready" | "none", ...} или
{"v": 1, "ok": false, "error": {"code": ..., "message": ...}}. Коды: bad_request,
unsupported_version, not_allowed, limit, rate_limited, data_locked, failed.
"""

from __future__ import annotations

import json
import logging
import threading
import time
from dataclasses import dataclass
from typing import Any, Callable

from core.errors import CoreError
from core.identity import identity_key
from core.service.tenants import FAILED, READY, STARTING, TenantLimit, TenantManager
from protocol import API_VERSION, paths

log = logging.getLogger(__name__)

PROTOCOL_VERSION = 1
MAX_LINE = 4096
SUPPORTED = [PROTOCOL_VERSION]
RETRY_MS = 250
# Не более N запросов в секунду от одного пользователя (с запасом на короткий всплеск).
RATE_PER_SECOND = 20.0
RATE_BURST = 40.0


@dataclass(frozen=True)
class Peer:
    """Клиент брокера, как его определила операционная система."""

    identity: Any  # SessionUser | WinUser
    pid: int | None = None
    # Причина отказа до разбора запроса (служебная учётная запись, root): ответ not_allowed.
    denied: str = ""
    # Клиент работает с правами администратора (повышенный токен Windows, root в Linux с названным пользователем):
    # брокер выдаёт ему токен администратора runtime пользователя, где параметры машины можно менять.
    admin: bool = False
    # uid клиента по данным ОС (Linux): root может назвать пользователя, чьи данные открыть.
    uid: int | None = None


def error(code: str, message: str, **extra: Any) -> dict[str, Any]:
    return {"v": PROTOCOL_VERSION, "ok": False, "error": {"code": code, "message": message, **extra}}


class RateLimiter:
    """Ведро токенов на пользователя."""

    def __init__(self, per_second: float = RATE_PER_SECOND, burst: float = RATE_BURST) -> None:
        self._per_second = per_second
        self._burst = burst
        self._lock = threading.Lock()
        self._buckets: dict[str, tuple[float, float]] = {}

    def allow(self, key: str) -> bool:
        now = time.monotonic()
        with self._lock:
            tokens, stamp = self._buckets.get(key, (self._burst, now))
            tokens = min(self._burst, tokens + (now - stamp) * self._per_second)
            if tokens < 1.0:
                self._buckets[key] = (tokens, now)
                return False
            self._buckets[key] = (tokens - 1.0, now)
            if len(self._buckets) > 1024:
                self._buckets = {k: v for k, v in self._buckets.items() if now - v[1] < 60}
            return True


class Broker:
    """Разбор запросов брокера; транспорт (сокет, канал) передаёт сюда строку и проверенного клиента."""

    def __init__(self, manager: TenantManager, *, endpoint: Callable[[], tuple[str, int]],
                 limiter: RateLimiter | None = None) -> None:
        self.manager = manager
        self._endpoint = endpoint
        self._limiter = limiter or RateLimiter()

    def handle(self, peer: Peer, line: bytes) -> dict[str, Any]:
        if peer.denied:
            return error("not_allowed", peer.denied)
        if len(line) > MAX_LINE:
            return error("bad_request", "Запрос слишком длинный")
        try:
            request = json.loads(line.decode("utf-8"))
        except (ValueError, UnicodeDecodeError):
            return error("bad_request", "Запрос должен быть строкой JSON")
        if not isinstance(request, dict):
            return error("bad_request", "Запрос должен быть объектом")
        version = request.get("v")
        if version not in SUPPORTED:
            return error("unsupported_version", f"Версия протокола брокера {version!r} не поддерживается",
                         supported=SUPPORTED)
        if not self._limiter.allow(identity_key(peer.identity)):
            return error("rate_limited", "Слишком много запросов")
        operation = request.get("op")
        try:
            if operation == "connect":
                return self._connect(peer)
            if operation == "status":
                return self._status(peer)
            if operation == "release":
                return {"v": PROTOCOL_VERSION, "ok": True}
        except TenantLimit as exc:
            return error("limit", exc.message)
        except CoreError as exc:
            return error(exc.code, exc.message)
        except Exception as exc:  # noqa: BLE001 - брокер не должен падать от одного запроса
            log.exception("Ошибка запроса брокера")
            return error("failed", str(exc) or type(exc).__name__)
        return error("bad_request", f"Неизвестная операция: {operation!r}")

    def _connect(self, peer: Peer) -> dict[str, Any]:
        if paths.portable_build():
            return self._portable_answer()
        tenant = self.manager.ensure(peer.identity, peer.pid)
        return self._answer(tenant, peer.admin)

    def _status(self, peer: Peer) -> dict[str, Any]:
        if paths.portable_build():
            return self._portable_answer()
        tenant = self.manager.get(peer.identity)
        if tenant is None:
            return {"v": PROTOCOL_VERSION, "ok": True, "state": "none"}
        return self._answer(tenant, peer.admin)

    def _answer(self, tenant, admin: bool = False) -> dict[str, Any]:
        view = tenant.view(admin)
        if tenant.state == FAILED:
            return error(tenant.error_code or "failed", tenant.error)
        answer: dict[str, Any] = {"v": PROTOCOL_VERSION, "ok": True, **view}
        if tenant.state == STARTING:
            answer["retry_ms"] = RETRY_MS
        elif tenant.state == READY:
            host, port = self._endpoint()
            runtime = tenant.runtime
            answer.update({
                "endpoint": {"host": host, "port": port},
                "api_version": API_VERSION,
                "service_version": runtime.version,
                "runtime": {"mode": "service", "storage": "user", "user": tenant.name, "machine_rights": admin},
            })
        return answer


    def _portable_answer(self) -> dict[str, Any]:
        """Переносная сборка: данные одни (папка программы), runtime пользователей нет. Клиент любого
        пользователя работает с системным runtime службы с полными правами: права администратора в
        переносной сборке нужны только для управления самой службой (решение пользователя)."""
        runtime = self.manager.system
        host, port = self._endpoint()
        return {
            "v": PROTOCOL_VERSION, "ok": True, "state": READY, "user": "",
            "token": runtime.token, "instance_id": runtime.instance_id,
            "storage": "system", "base": str(runtime.base),
            "endpoint": {"host": host, "port": port},
            "api_version": API_VERSION,
            "service_version": runtime.version,
            "runtime": {"mode": "service", "storage": "system", "user": "", "machine_rights": True},
        }


def encode(response: dict[str, Any]) -> bytes:
    return json.dumps(response, ensure_ascii=False, separators=(",", ":")).encode("utf-8") + b"\n"
