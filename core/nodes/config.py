"""Настройки нод: параметры ноды (раздел настроек `nodes`) и записи нод (таблица `nodes`).

Параметры раздела: приём подключений, показ в дереве, такт опроса, `private_key`
(служебный ключ Ed25519 сервера ноды, им подписан TLS-сертификат), `access_secret` и
`instance_id`. Записи удалённых нод - строки таблицы (core/nodes/tables.py). Секреты
(`private_key`, `access_secret`, `secret` записи) хранятся через core.secrets, в памяти
открыты. Пустой `secret` записи - подключение служебным мастер-ключом. Неизвестные поля
раздела сохраняются при записи.
"""

from __future__ import annotations

from dataclasses import dataclass, fields
from typing import Any

from core import secrets
from core.nodes.tables import DEFAULT_PORT
from core.storage.secret_fields import NODE_ACCESS_SECRET as ACCESS_SECRET
from core.storage.secret_fields import NODE_PRIVATE_KEY as PRIVATE_KEY
from core.storage.secret_fields import NODE_RECORD_SECRET as RECORD_SECRET

DEFAULT_LISTEN_PORT = DEFAULT_PORT


@dataclass(frozen=True)
class NodeRecord:
    """Нода, к которой подключается эта копия."""

    iid: str = ""
    name: str = ""  # Подпись секции в дереве
    host: str = ""
    port: int = DEFAULT_LISTEN_PORT
    pubkey: str = ""  # Открытый ключ TLS ноды (base64 raw 32 байта)
    secret: str = ""  # Секрет ключа доступа (base64); пусто - мастер-ключ
    # Видимость и опрос: False - секции нет, клиент не запущен, запись сохраняется.
    autoconnect: bool = True


@dataclass(frozen=True)
class NodesConfig:
    listen_enabled: bool = False  # приём подключений нод включает человек (решение пользователя)
    listen_port: int = DEFAULT_LISTEN_PORT
    show_in_tree: bool = True
    # Такт клиента; дерево проверяется каждые 5 тактов, статусы - отдельно.
    poll_interval_sec: int = 5
    private_key: str = ""
    access_secret: str = ""
    instance_id: str = ""
    nodes: tuple[NodeRecord, ...] = ()
    load_error: str = ""


_CONFIG_FIELDS = {item.name for item in fields(NodesConfig)} - {"nodes", "load_error"}


def _record(row: dict[str, Any]) -> NodeRecord:
    """Запись из строки таблицы (секрет раскрывается)."""
    secret = row.get("secret") or ""
    return NodeRecord(iid=row["iid"], name=row["name"], host=row["host"], port=row["port"], pubkey=row["pubkey"],
                      secret=secrets.reveal_or_empty(secret, RECORD_SECRET) if secret else "",
                      autoconnect=bool(row["autoconnect"]))


def load_nodes_config(document: dict[str, Any], rows: list[dict[str, Any]] | None = None) -> NodesConfig:
    """Параметры раздела nodes и записи нод (строки таблицы) с открытыми секретами;
    неверные значения раздела - значения по умолчанию."""
    records = tuple(_record(row) for row in rows or ())
    section = document.get("nodes")
    if not isinstance(section, dict):
        return NodesConfig(nodes=records)
    defaults = NodesConfig()
    values: dict[str, Any] = {}
    for key in _CONFIG_FIELDS:
        if key not in section:
            continue
        value = section[key]
        default = getattr(defaults, key)
        if type(default) is bool:
            ok = isinstance(value, bool)
        elif type(default) is int:
            ok = type(value) is int
        else:
            ok = isinstance(value, str)
        if ok:
            values[key] = value
    error = ""
    stored_secret = values.get("access_secret") or ""
    if stored_secret:
        values["access_secret"] = secrets.reveal_or_empty(stored_secret, ACCESS_SECRET)
        if not values["access_secret"]:
            error = "Не удалось расшифровать ключ доступа ноды"
    stored_key = values.get("private_key") or ""
    if stored_key:
        values["private_key"] = secrets.reveal_or_empty(stored_key, PRIVATE_KEY)
        if not values["private_key"]:
            error = error or "Не удалось расшифровать ключ сервера ноды"
    return NodesConfig(**values, nodes=records, load_error=error)


def section_document(config: NodesConfig, previous: Any = None) -> dict[str, Any]:
    """Раздел для записи: секреты защищены, чужие поля раздела сохранены (записи нод - в таблице)."""
    out = dict(previous) if isinstance(previous, dict) else {}
    out.pop("nodes", None)
    for key in _CONFIG_FIELDS:
        out[key] = getattr(config, key)
    out["access_secret"] = secrets.protect(config.access_secret or "", ACCESS_SECRET)
    out["private_key"] = secrets.protect(config.private_key or "", PRIVATE_KEY)
    return out


def record_rows(config: NodesConfig, stored: list[dict[str, Any]] | None = None) -> list[dict[str, Any]]:
    """Строки таблицы записей нод: секреты защищены. Неизменный секрет записи (сравнение с
    открытым значением stored) не перешифровывается."""
    previous = {row["iid"]: row.get("secret") or "" for row in stored or ()}
    rows = []
    for record in config.nodes:
        old = previous.get(record.iid, "")
        if old and secrets.reveal_or_empty(old, RECORD_SECRET) == record.secret:
            secret = old
        else:
            secret = secrets.protect(record.secret or "", RECORD_SECRET)
        rows.append({"iid": record.iid, "name": record.name, "host": record.host, "port": record.port,
                     "pubkey": record.pubkey, "secret": secret, "autoconnect": record.autoconnect})
    return rows
