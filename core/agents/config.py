"""Параметры агентов хостов: раздел `agents` config.conf (машинный).

`listen_enabled`/`listen_port` - сервер агентов; `interval_sec` - такт отчётов (агент берёт его
из каждого ответа, переустановка не нужна); `public_address` - адрес ядра для агентов (пусто: мастер берёт адрес, по которому
подключился к хосту, ключ ручной установки - адреса этой машины). Правка адреса и MAC записи
хоста - отметка привязки агента (`agents.update_host`), а не параметр раздела. `private_key` (ключ TLS сервера, им подписан
сертификат, отпечаток которого закрепляет агент) и `enroll_secret` (секрет ключа ручной
установки) хранятся через core.secrets. Неизвестные поля раздела сохраняются при записи.
"""

from __future__ import annotations

from dataclasses import dataclass, fields, replace
from typing import Any

from core import secrets
from core.errors import Invalid
from core.storage.secret_fields import AGENT_ENROLL_SECRET, AGENT_PRIVATE_KEY

DEFAULT_PORT = 8802
INTERVAL_RANGE = (10, 3600)


@dataclass(frozen=True)
class AgentsConfig:
    listen_enabled: bool = False  # приём отчётов включает человек или мастер
    listen_port: int = DEFAULT_PORT
    interval_sec: int = 60
    public_address: str = ""
    private_key: str = ""
    enroll_secret: str = ""
    load_error: str = ""


SECRET_FIELDS = {"private_key": AGENT_PRIVATE_KEY, "enroll_secret": AGENT_ENROLL_SECRET}
_CONFIG_FIELDS = {item.name for item in fields(AgentsConfig)} - {"load_error"}
# Поля, которые меняет окно (PATCH /agents/settings).
EDITABLE = ("listen_enabled", "listen_port", "interval_sec", "public_address")


def load_agents_config(document: dict[str, Any]) -> AgentsConfig:
    """Раздел agents с открытыми секретами; неверные значения - значения по умолчанию."""
    section = document.get("agents")
    if not isinstance(section, dict):
        return AgentsConfig()
    defaults = AgentsConfig()
    values: dict[str, Any] = {}
    for key in _CONFIG_FIELDS:
        if key not in section:
            continue
        value, default = section[key], getattr(defaults, key)
        if type(default) is bool:
            ok = isinstance(value, bool)
        elif type(default) is int:
            ok = type(value) is int
        else:
            ok = isinstance(value, str)
        if ok:
            values[key] = value
    try:
        values = _checked(values)
    except Invalid:
        values = {key: value for key, value in values.items() if key not in EDITABLE}
    error = ""
    for key, purpose in SECRET_FIELDS.items():
        stored = values.get(key) or ""
        if stored:
            values[key] = secrets.reveal_or_empty(stored, purpose)
            if not values[key]:
                error = error or "Не удалось расшифровать ключи сервера агентов"
    return AgentsConfig(**values, load_error=error)


def _checked(values: dict[str, Any]) -> dict[str, Any]:
    out = dict(values)
    port = out.get("listen_port", DEFAULT_PORT)
    if type(port) is not int or not 1 <= port <= 65535:
        raise Invalid("Порт сервера агентов - целое число от 1 до 65535")
    interval = out.get("interval_sec", 60)
    if type(interval) is not int or not INTERVAL_RANGE[0] <= interval <= INTERVAL_RANGE[1]:
        raise Invalid(f"Интервал отчётов - от {INTERVAL_RANGE[0]} до {INTERVAL_RANGE[1]} секунд")
    address = out.get("public_address", "")
    if not isinstance(address, str) or len(address) > 255 or any(char.isspace() or char in "/?#@\\"
                                                                  for char in address.strip()):
        raise Invalid("Адрес ядра для агентов - имя или IP без схемы и пути")
    if "public_address" in out:
        out["public_address"] = address.strip()
    if "listen_enabled" in out and not isinstance(out["listen_enabled"], bool):
        raise Invalid("listen_enabled - логическое значение")
    return out


def merge_settings(config: AgentsConfig, changes: Any) -> AgentsConfig:
    """Изменения окна поверх параметров; неизвестное поле или неверное значение - Invalid."""
    if not isinstance(changes, dict):
        raise Invalid("Ожидается объект изменений")
    unknown = set(changes) - set(EDITABLE)
    if unknown:
        raise Invalid(f"Неизвестная настройка агентов: {sorted(unknown)[0]}")
    values = {key: getattr(config, key) for key in EDITABLE} | changes
    return replace(config, **_checked(values))


def section_document(config: AgentsConfig, previous: Any = None) -> dict[str, Any]:
    """Раздел для записи: секреты защищены, чужие поля раздела сохранены."""
    out = dict(previous) if isinstance(previous, dict) else {}
    for key in _CONFIG_FIELDS:
        out[key] = getattr(config, key)
    for key, purpose in SECRET_FIELDS.items():
        out[key] = secrets.protect(getattr(config, key) or "", purpose)
    return out


def public_settings(config: AgentsConfig) -> dict[str, Any]:
    return {key: getattr(config, key) for key in EDITABLE}
