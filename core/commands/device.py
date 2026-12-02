"""Хост для исполнителей команд: поля хоста, нужные выполнению."""

from __future__ import annotations

from dataclasses import dataclass
from typing import Any


@dataclass
class Device:
    iid: str
    name: str
    host: str
    port: int | None = None
    mac_address: str | None = None
    credential_iid: str | None = None
    # Исключение sudo хоста: False = не повышать права, иначе None (normalize_use_sudo).
    use_sudo: bool | None = None
    # None - наследовать ssh.locale, "" - не экспортировать локаль.
    locale: str | None = None

    @classmethod
    def from_host(cls, data: dict[str, Any]) -> "Device":
        """Хост из hosts.json; неверные значения читаются как в DeviceModel."""
        port = data.get("port")
        if isinstance(port, bool) or not isinstance(port, int) or not 0 < port < 65536:
            try:
                port = int(str(port)) if port not in (None, "") else None
            except ValueError:
                port = None
            if port is not None and not 0 < port < 65536:
                port = None
        locale = data.get("locale")
        if locale is not None and not isinstance(locale, str):
            locale = None
        mac = data.get("mac_address")
        credential = data.get("credential_iid")
        return cls(
            iid=str(data.get("iid") or ""),
            name=str(data.get("name") or ""),
            host=str(data.get("host") or ""),
            port=port,
            mac_address=str(mac) if mac else None,
            credential_iid=str(credential) if credential else None,
            # True из старых hosts.json читается как None (normalize_use_sudo).
            use_sudo=False if data.get("use_sudo") is False else None,
            locale=locale,
        )
