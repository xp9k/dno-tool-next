"""Адреса широковещательной рассылки активных IPv4-интерфейсов (Wake-on-LAN)."""

from __future__ import annotations

import ipaddress
import socket


def broadcast_addresses() -> list[str]:
    """Directed broadcast каждого IPv4-интерфейса (например 192.168.1.255).

    Ограниченный broadcast 255.255.255.255 ядро отправляет только через основной
    интерфейс, и хосты других подсетей пакет не получают. Пропускаются loopback,
    link-local и адреса без маски. Ошибка или пустой результат - пустой список:
    вызывающий берёт 255.255.255.255.
    """
    try:
        import psutil
    except Exception:  # noqa: BLE001 - без psutil остаётся общий адрес
        return []
    found: set[str] = set()
    try:
        for addresses in psutil.net_if_addrs().values():
            for item in addresses:
                if item.family != socket.AF_INET:
                    continue
                address, netmask = item.address, item.netmask
                if not address or not netmask:
                    continue
                if address.startswith("127.") or address.startswith("169.254."):
                    continue
                try:
                    broadcast = str(ipaddress.IPv4Interface(f"{address}/{netmask}").network.broadcast_address)
                except ValueError:
                    continue
                if broadcast != address:
                    found.add(broadcast)
    except Exception:  # noqa: BLE001
        return []
    return list(found)
