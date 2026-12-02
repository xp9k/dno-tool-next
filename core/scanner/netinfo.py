"""Подсеть машины оператора для поля диапазона сканера."""

from __future__ import annotations

import ipaddress
import socket


def _default_route_source_ip() -> str | None:
    """Адрес источника маршрута по умолчанию (connect UDP без отправки пакетов)."""
    sock = None
    try:
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        sock.settimeout(0)
        try:
            sock.connect(("8.8.8.8", 80))
        except OSError:
            return None
        return sock.getsockname()[0] or None
    except Exception:  # noqa: BLE001
        return None
    finally:
        if sock is not None:
            try:
                sock.close()
            except Exception:  # noqa: BLE001
                pass


def _iter_ipv4_nics() -> list[tuple[str, str]]:
    """IPv4-адреса сетевых интерфейсов (адрес, маска) без loopback и link-local."""
    try:
        import psutil
    except Exception:  # noqa: BLE001
        return []
    nics = []
    try:
        for addrs in psutil.net_if_addrs().values():
            for snic in addrs:
                if snic.family != socket.AF_INET or not snic.address or not snic.netmask:
                    continue
                if snic.address.startswith(("127.", "169.254.")):
                    continue
                nics.append((snic.address, snic.netmask))
    except Exception:  # noqa: BLE001
        return []
    return nics


def _is_rfc1918(ip: str) -> bool:
    try:
        return ipaddress.ip_address(ip).is_private
    except ValueError:
        return False


def default_ipv4_interface() -> ipaddress.IPv4Interface | None:
    """Интерфейс маршрута по умолчанию, иначе первый адрес (с предпочтением частных)."""
    source = _default_route_source_ip()
    if source:
        for addr, netmask in _iter_ipv4_nics():
            if addr == source:
                try:
                    return ipaddress.IPv4Interface(f"{addr}/{netmask}")
                except ValueError:
                    break
    best = None
    for addr, netmask in _iter_ipv4_nics():
        try:
            iface = ipaddress.IPv4Interface(f"{addr}/{netmask}")
        except ValueError:
            continue
        if best is None or (_is_rfc1918(addr) and not _is_rfc1918(str(best.ip))):
            best = iface
    return best


def default_subnet() -> str:
    """Подсеть машины; /32 (точка-точка VPN) - как /24 от адреса; иначе 192.168.1.0/24."""
    try:
        iface = default_ipv4_interface()
        if iface is not None:
            if iface.network.prefixlen < 32:
                return str(iface.network)
            return ".".join(str(iface.ip).split(".")[:3]) + ".0/24"
    except Exception:  # noqa: BLE001
        pass
    return "192.168.1.0/24"
