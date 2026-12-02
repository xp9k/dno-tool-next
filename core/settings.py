"""Параметры проверок доступности и порта API из документа настроек.

Берутся разделы `network`, `ssh` и `core` документа SettingsStore. Неверное значение
заменяется значением по умолчанию с предупреждением.
"""

from __future__ import annotations

import logging
from dataclasses import dataclass
from typing import Any

log = logging.getLogger(__name__)


@dataclass(frozen=True)
class CoreSettings:
    ping_interval: int = 30  # секунды между проверками хоста
    ping_timeout: float = 2.0  # таймаут TCP-подключения, секунды
    thread_count: int = 8  # лимит одновременных проверок
    ssh_port: int = 22  # порт проверки, если у хоста свой не задан
    core_port: int = 0  # порт API ядра, 0 = любой свободный
    # Служба обслуживает пользователей без прав администратора (раздел [core] системного config.conf).
    broker_enabled: bool = True  # принимать клиентов через брокер
    max_tenants: int = 16  # одновременно открытых runtime пользователей
    tenant_idle_seconds: float = 60.0  # через сколько без клиентов и работы runtime пользователя выгружается


def _number(section: dict, key: str, default, low, high, kind):
    value = section.get(key, default)
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        log.warning("Настройки: %s=%r заменено на %r", key, value, default)
        return default
    if kind is int and value != int(value):
        log.warning("Настройки: %s=%r заменено на %r", key, value, default)
        return default
    if not low <= value <= high:
        log.warning("Настройки: %s=%r вне %s..%s, взято %r", key, value, low, high, default)
        return default
    return kind(value)


def settings_from_document(data: Any) -> CoreSettings:
    if not isinstance(data, dict):
        data = {}

    def section(name: str) -> dict:
        value = data.get(name)
        return value if isinstance(value, dict) else {}

    network, ssh, core = section("network"), section("ssh"), section("core")
    defaults = CoreSettings()
    return CoreSettings(
        ping_interval=_number(network, "ping_interval", defaults.ping_interval, 1, 3600, int),
        ping_timeout=_number(network, "ping_timeout", defaults.ping_timeout, 0.1, 60, float),
        thread_count=_number(network, "thread_count", defaults.thread_count, 1, 1024, int),
        ssh_port=_number(ssh, "port", defaults.ssh_port, 1, 65535, int),
        core_port=_number(core, "port", defaults.core_port, 0, 65535, int),
        broker_enabled=core.get("broker_enabled", True) is not False,
        max_tenants=_number(core, "max_tenants", defaults.max_tenants, 1, 256, int),
        tenant_idle_seconds=_number(core, "tenant_idle_seconds", defaults.tenant_idle_seconds, 1, 86400, float),
    )
