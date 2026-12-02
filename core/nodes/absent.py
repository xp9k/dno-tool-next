"""Ноды в пользовательском runtime службы: их подключает и ведёт только системный runtime.

Окна и маршруты обращаются к `runtime.node_clients`. У пользовательского runtime (core/runtime.py,
профиль tenant) нод нет: хосты нод в его дереве не показываются, задания идут на его хостах.
Объект отвечает на те же вызовы пустыми значениями, чтобы остальной код не знал о профиле.
"""

from __future__ import annotations

from typing import Any

from core.errors import NotFound

_MESSAGE = "Ноды подключает служба: их хосты в пользовательских данных недоступны"


class NoNodeClients:
    """Замена NodeClientManager без нод."""

    on_host_online: Any = None
    on_device_snapshot: Any = None

    def sync(self) -> None:
        return None

    def stop(self) -> None:
        return None

    def drop_client(self, client_id: str) -> None:
        return None

    def set_visible(self, client_id: str, visible: bool) -> None:
        return None

    def set_status_subscription(self, client_id: str, iids: list[str]) -> int:
        return 0

    def set_thumbnail_subscription(self, client_id: str, iids: list[str], icon_width: int) -> int:
        return 0

    def status_items(self) -> list[dict]:
        return []

    def views(self) -> list[dict]:
        return []

    def client(self, iid: str) -> None:
        return None

    def resolve(self, ref: str) -> tuple[None, str, None]:
        return None, "", None

    def device_info_cached(self, iid: str) -> dict:
        raise NotFound(_MESSAGE)

    def device_info_start(self, client_id: str, iid: str, profile: str, names: list[str] | None) -> dict:
        raise NotFound(_MESSAGE)

    def device_info_release(self, request_id: str, client_id: str) -> bool:
        return False

    def vnc_params(self, ref: str) -> dict:
        raise NotFound(_MESSAGE)

    def vnc_screens(self, ref: str, width: int, height: int) -> dict:
        raise NotFound(_MESSAGE)

    def vnc_action(self, ref: str, feature: str, args: dict) -> dict:
        raise NotFound(_MESSAGE)

    async def open_vnc_tunnel(self, ref: str) -> tuple:
        raise NotFound(_MESSAGE)
