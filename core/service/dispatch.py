"""Один сервер, несколько приложений: запрос уходит в runtime по токену.

Системное приложение отвечает всем, у кого токен службы (администратор), на «без токена» (/health)
и на неизвестный токен (там 401). Токен пользователя выдаёт брокер (core/service/broker.py), он
открывает приложение runtime этого пользователя, а на время запроса привязывает его контекст
(core/context.py): настройки SSH, ящик секретов и пулы принадлежат runtime пользователя.

Клиент администратора (root через pkexec, повышенный токен Windows) получает от брокера токен
администратора: он работает с теми же данными пользователя и теми же маршрутами, а параметры машины
меняет сам. Смешанные настройки (/settings, /thumbnails/settings, ...) пишет его runtime: машинные ключи
уходят в хранилище службы (core.context.machine_admin, core/storage/machine.py), а маршруты службы
(веб, ноды, служебные действия Veyon) выполняет системный runtime (core.api.policy).
"""

from __future__ import annotations

from typing import Any

from core import context
from core.api import policy
from core.security import bearer_token
from core.service.tenants import TenantManager


def _with_token(scope: dict, token: str) -> dict:
    """Запрос с токеном приложения-получателя: токен администратора проверяет диспетчер, не приложение."""
    headers = [(name, value) for name, value in scope.get("headers") or () if name != b"authorization"]
    headers.append((b"authorization", b"Bearer " + token.encode("latin-1")))
    return {**scope, "headers": headers}


class TenantDispatcher:
    """ASGI-приложение: выбор приложения runtime по Bearer-токену."""

    def __init__(self, system_app: Any, manager: TenantManager) -> None:
        self.system_app = system_app
        self.manager = manager
        self._system_context = manager.system.ctx

    async def __call__(self, scope: dict, receive: Any, send: Any) -> None:
        if scope["type"] in ("http", "websocket"):
            presented = None
            for name, value in scope.get("headers") or ():
                if name == b"authorization":
                    presented = bearer_token(value.decode("latin-1"))
                    break
            access = self.manager.resolve_access(presented)
            if access is not None:
                tenant, admin = access
                self.manager.touch(tenant)
                if admin:
                    method = scope.get("method") or "GET"
                    if scope["type"] == "http" and policy.belongs_to_system_runtime(method, scope.get("path", "")):
                        # Маршрут службы: его выполняет системный runtime по токену службы.
                        with context.bind(self._system_context):
                            await self.system_app(_with_token(scope, self.manager.system.token), receive, send)
                        return
                    with context.bind(tenant.runtime.ctx), context.bind_machine_admin():
                        await tenant.admin_app(_with_token(scope, tenant.runtime.token), receive, send)
                    return
                with context.bind(tenant.runtime.ctx):
                    await tenant.app(scope, receive, send)
                return
            # Администратор и запросы без токена: системный runtime (его потоки маршрутов - в его контексте).
            with context.bind(self._system_context):
                await self.system_app(scope, receive, send)
            return
        await self.system_app(scope, receive, send)

    def __getattr__(self, name: str) -> Any:
        # uvicorn и тесты читают свойства приложения (state, routes): их хозяин - системное приложение.
        return getattr(self.system_app, name)
