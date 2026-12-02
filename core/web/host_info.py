"""Сведения о хосте для подсказки: общий сбор для веб-интерфейса и сервера ноды.

Проверка порта SSH (1 с), запуск сбора службой ядра (кэш 60 с и защита от повторов
сохраняются), ожидание первого сбора до `wait_sec`. Поля - выбор запрашивающего
(оператор ноды передаёт свои), без выбора - поля подсказки, выбранные в клиенте.
"""

from __future__ import annotations

import asyncio
from typing import Any

# Подписи живых полей подсказки.
HOST_INFO_LABELS = {
    "user": "Текущий пользователь", "user_full": "Полное имя пользователя", "hostname": "Имя компьютера",
    "login_time": "Время входа", "uptime": "Время работы системы", "boot_time": "Время загрузки",
    "os": "Операционная система", "load": "Нагрузка CPU", "memory": "Память", "sessions": "Активных сеансов",
    "vnc": "VNC-сервер", "recording": "Удалённая запись",
}


def _unavailable(reason: str) -> dict[str, Any]:
    return {"ok": False, "reason": reason, "fields": {}, "rows": []}


async def collect_host_info(runtime: Any, host: dict[str, Any] | None, fields: list[str] | None = None, *,
                            source: str = "web", wait_sec: float = 4.0) -> dict[str, Any]:
    """{"ok", "fields": {ключ: значение}, "rows": [[подпись, значение]]} или отказ с `reason`
    (not_found, offline, no_data)."""
    if not host:
        return _unavailable("not_found")
    address = str(host.get("host") or "")
    port = host.get("port")
    port = port if type(port) is int and 1 <= port <= 65535 else int(runtime.settings.ssh_port or 22)
    alive = await asyncio.wrap_future(runtime._prober.probe(
        address, port, 1.0, metadata={"type": "host_info_ping", "host": address, "source": source}))
    if not alive:
        return _unavailable("offline")
    service = getattr(runtime, "host_info", None)
    iid = str(host.get("iid") or "")
    if service is None or not iid:
        return _unavailable("no_data")
    # Только постановка сбора: срок кэша и защита от повторов остаются за службой.
    service.request(iid)
    loop = asyncio.get_running_loop()
    deadline = loop.time() + max(0.0, float(wait_sec))
    snap = service.get(iid)
    while snap is None and iid in service.snapshot()["fetching"] and loop.time() < deadline:
        await asyncio.sleep(0.05)
        snap = service.get(iid)
    snap = service.get(iid)
    if snap is None:
        return _unavailable("no_data")
    enabled = [key for key in fields if key in HOST_INFO_LABELS] if fields else service.enabled_fields()
    out: dict[str, Any] = {"ok": True, "fields": {}, "rows": []}
    for key in enabled:
        value = snap.field(key)
        if value:
            out["fields"][key] = value
            out["rows"].append([HOST_INFO_LABELS.get(key, key), value])
    return out
