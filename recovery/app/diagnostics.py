"""Понятные сводки диагностики. Отсутствие данных не означает исправность."""

from __future__ import annotations

import ipaddress
import json
from pathlib import Path

import remote_clone as host


def smart_summary(raw: str, code: int) -> list[str]:
    """SMART ATA, SCSI и NVMe из JSON smartctl."""
    try:
        info = json.loads(raw)
    except ValueError:
        info = {}
    if not isinstance(info, dict):
        info = {}
    passed = (info.get("smart_status") or {}).get("passed")
    nvme = info.get("nvme_smart_health_information_log") or {}
    if passed is False or code & 8 or nvme.get("critical_warning"):
        status = "Внимание: накопитель сообщил о проблеме"
    elif passed is True:
        status = "Самодиагностика SMART пройдена"
    else:
        status = "Состояние SMART неизвестно"
    lines = [status]
    if code & 7:
        lines.append("Внимание: часть данных SMART недоступна")
    if code & 0xF0:
        lines.append("Внимание: проверьте атрибуты и журнал ошибок")
    for title, value, unit in (
        ("Модель", info.get("model_name") or info.get("product"), ""),
        ("Серийный номер", info.get("serial_number"), ""),
        ("Температура", (info.get("temperature") or {}).get("current"), " °C"),
        ("Наработка", (info.get("power_on_time") or {}).get("hours"), " ч"),
        ("Включений", info.get("power_cycle_count"), ""),
        ("Израсходовано ресурса NVMe", nvme.get("percentage_used"), "%"),
        ("Резерв NVMe", nvme.get("available_spare"), "%"),
        ("Ошибки носителя NVMe", nvme.get("media_errors"), ""),
        ("Ошибки ATA", (info.get("ata_smart_error_log") or {}).get("summary", {}).get("count"), ""),
    ):
        if value is not None:
            lines.append(f"{title}: {value}{unit}")
    labels = {
        "Reallocated_Sector_Ct": "Переназначенные секторы",
        "Current_Pending_Sector": "Нестабильные секторы",
        "Offline_Uncorrectable": "Неисправимые ошибки",
        "UDMA_CRC_Error_Count": "Ошибки CRC",
    }
    for attr in (info.get("ata_smart_attributes") or {}).get("table") or []:
        label = labels.get(attr.get("name"))
        if label:
            lines.append(f"{label}: {attr.get('raw', {}).get('value', '?')}")
    return lines


def equipment() -> list[str]:
    """Оборудование по данным ядра Linux без дополнительных утилит."""
    info = Path("/sys/class/dmi/id")
    lines = []
    for title, field in (
        ("Производитель", "sys_vendor"),
        ("Модель", "product_name"),
        ("Плата", "board_name"),
        ("Версия BIOS", "bios_version"),
    ):
        value = host.read_text(str(info / field)).strip()
        if value:
            lines.append(f"{title}: {value}")
    for line in host.read_text("/proc/cpuinfo").splitlines():
        if line.startswith("model name"):
            lines.append("Процессор: " + line.partition(":")[2].strip())
            break
    return lines


def connection(net: tuple[str, str, str, str], peer: str, status: str) -> list[str]:
    """Проверка локальной линии и маршрута без вмешательства в действующий сеанс."""
    ip, interface, gateway, error = net
    lines = [interface or "Нет Ethernet", error or "Линия активна", "IPv4: " + (ip or "нет адреса")]
    for dev in host.ip_json(["addr", "show"]):
        if dev.get("link_type") == "ether":
            state = {"UP": "есть связь", "DOWN": "линия неактивна"}.get(dev.get("operstate"), "нет данных")
            lines.append(f"{dev['ifname']}  {dev.get('address', '')}  {state}")
    if gateway:
        result = host.run(["ping", "-n", "-c", "1", "-W", "2", gateway], timeout=5, check=False)
        lines.append(f"Шлюз {gateway}: " + ("ответил" if result.returncode == 0 else "нет ответа ICMP"))
    else:
        lines.append("Шлюз по умолчанию не задан")
    if peer:
        try:
            address = str(ipaddress.IPv4Address(peer))
        except ValueError:
            lines.append(f"Сервер: {peer}")
        else:
            route = host.run(["ip", "-4", "route", "get", address], check=False)
            lines.append("Маршрут: " + (route.stdout.splitlines()[0] if route.stdout else "нет маршрута к серверу"))
    else:
        lines.append("Адрес сервера не задан в профиле")
    return [*lines, "", status]
