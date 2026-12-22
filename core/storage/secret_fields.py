"""Где лежат секреты: поля документа настроек и столбцы таблиц, один список для переноса,
экспорта и импорта.

Обратимые секреты привязаны к назначению поля (core.secrets, AAD), поэтому
перешифровать их другим ключом можно только зная, какое поле какое. Новое поле с
секретом добавляется сюда, и его сразу понимают перенос, экспорт и импорт.

Столбцы таблиц с обратимыми секретами: credentials.secret, nodes.secret,
ssh_keys.private_key (перешифровывает rewrap_rows). Хэш пароля консоли Recovery (recovery.console_password)
переносится как есть, экспорт без пароля его вырезает (strip_settings). Хэши паролей входа (web_users.password_hash)
и токенов агентов хостов (agents.token_hash) не зависят от ключа: переносятся как есть, экспорт
без пароля их вырезает (strip_rows).
"""

from __future__ import annotations

import copy
from collections.abc import Iterator
from typing import Any

from core import secrets

# Назначения обратимых секретов (core.secrets: значение привязано к полю).
# Столбец credentials.secret (core/storage/credentials.py).
CREDENTIAL_SECRET = "credential.secret"
NODE_ACCESS_SECRET = "nodes.access_secret"
NODE_PRIVATE_KEY = "nodes.private_key"
# Столбец nodes.secret (core/nodes/tables.py).
NODE_RECORD_SECRET = "nodes.record.secret"
# Столбец ssh_keys.private_key: закрытые ключи SSH ядра (core/storage/key_store.py).
CORE_SSH_KEY = "ssh_keys.private_key"
LDAP_BIND_PASSWORD = "web.ldap.bind_password"
# Сервер агентов хостов: ключ TLS и секрет ключа ручной установки (раздел agents).
AGENT_PRIVATE_KEY = "agents.private_key"
AGENT_ENROLL_SECRET = "agents.enroll_secret"
# Свой ключ TLS ядра (раздел tls, поле private_key; core/tls_key.py).
TLS_SECTION = "tls"
TLS_PRIVATE_KEY = "tls.private_key"
# Общий пароль VNC хостов (раздел vnc, поле password).
VNC_PASSWORD = "vnc.password"
# Секрет в данных инструмента: значение {"$secret": "<защищённое значение>"}.
TOOL_SECRET_KEY = "$secret"


def tool_purpose(namespace: str, key: str) -> str:
    return f"tool:{namespace}:{key}"


def host_data_purpose(namespace: str, iid: str, key: str) -> str:
    """Назначение секрета в данных инструмента по хосту: привязан и к хосту."""
    return f"hostdata:{namespace}:{iid}:{key}"


def _items(container: Any, key: str) -> list[dict]:
    value = container.get(key) if isinstance(container, dict) else None
    return [item for item in value if isinstance(item, dict)] if isinstance(value, list) else []


def secret_fields(document: dict[str, Any]) -> Iterator[tuple[dict, str, str]]:
    """(словарь, ключ, назначение) каждого обратимого секрета документа настроек."""
    nodes = document.get("nodes")
    if isinstance(nodes, dict):
        yield nodes, "access_secret", NODE_ACCESS_SECRET
        yield nodes, "private_key", NODE_PRIVATE_KEY
    agents = document.get("agents")
    if isinstance(agents, dict):
        yield agents, "private_key", AGENT_PRIVATE_KEY
        yield agents, "enroll_secret", AGENT_ENROLL_SECRET
    web = document.get("web")
    if isinstance(web, dict) and isinstance(web.get("ldap"), dict):
        yield web["ldap"], "bind_password", LDAP_BIND_PASSWORD
    vnc = document.get("vnc")
    if isinstance(vnc, dict):
        yield vnc, "password", VNC_PASSWORD
    tls = document.get(TLS_SECTION)
    if isinstance(tls, dict):
        yield tls, "private_key", TLS_PRIVATE_KEY


def tls_key_stored(document: Any) -> str:
    """Свой ключ TLS ядра в документе настроек, как хранится (нет - пусто)."""
    section = document.get(TLS_SECTION) if isinstance(document, dict) else None
    stored = section.get("private_key") if isinstance(section, dict) else None
    return stored if isinstance(stored, str) else ""


def replaced_sections(current: dict[str, Any], incoming: dict[str, Any]) -> tuple[dict[str, Any], list[str]]:
    """(записать, удалить) при замене настроек целиком. Свой ключ TLS ядра без замены не удаляется: в источнике
    его нет (архив без паролей, другое хранилище), а потерянный ключ не восстановить и хосты им настроены."""
    write = dict(incoming)
    if not tls_key_stored(write):
        write.pop(TLS_SECTION, None)
    return write, [key for key in current if key not in write and key != TLS_SECTION]


def reveal_vnc_password(document: Any, box: Any = None) -> str:
    """Открытый пароль VNC из документа настроек (нет или не раскрывается - пусто)."""
    vnc = document.get("vnc") if isinstance(document, dict) else None
    stored = vnc.get("password") if isinstance(vnc, dict) else None
    if not isinstance(stored, str) or not stored:
        return ""
    return secrets.reveal_or_empty(stored, VNC_PASSWORD, box)


def rewrap_settings(document: dict[str, Any], source: secrets.SecretBox, target: secrets.SecretBox,
                    report: list[str] | None = None) -> dict[str, Any]:
    """Копия документа, где каждый секрет перешифрован ключом target.

    Нераскрываемый секрет (чужой ключ, повреждён) очищается с записью в report.
    Хэши паролей входа переносятся как есть.
    """
    data = copy.deepcopy(document)
    for container, key, purpose in secret_fields(data):
        value = container.get(key)
        if not isinstance(value, str) or not value:
            continue
        try:
            container[key] = source.rewrap(value, purpose, target)
        except secrets.SecretError as exc:
            container[key] = ""
            if report is not None:
                report.append(exc.message)
    return data


def strip_settings(document: dict[str, Any]) -> dict[str, Any]:
    """Копия документа без секретов (экспорт без паролей)."""
    data = copy.deepcopy(document)
    for container, key, _purpose in secret_fields(data):
        if container.get(key):
            container[key] = ""
    # Хэш пароля консоли Recovery от ключа не зависит, но в экспорт без паролей не идёт.
    recovery = data.get("recovery")
    if isinstance(recovery, dict) and recovery.get("console_password"):
        recovery["console_password"] = ""
    return data


def rewrap_rows(rows: list[dict[str, Any]] | None, field: str, purpose: str, source: secrets.SecretBox | None,
                target: secrets.SecretBox | None, report: list[str] | None = None) -> list[dict[str, Any]] | None:
    """Копия записей таблицы, где секрет в поле field перешифрован ключом target
    (None - секрет вырезается). Нераскрываемый секрет очищается с записью в report."""
    if rows is None:
        return None
    out = copy.deepcopy(rows)
    for row in out:
        value = row.get(field) if isinstance(row, dict) else None
        if not isinstance(value, str) or not value:
            continue
        if source is None or target is None:
            row[field] = ""
            continue
        try:
            row[field] = source.rewrap(value, purpose, target)
        except secrets.SecretError as exc:
            row[field] = ""
            if report is not None:
                report.append(exc.message)
    return out


def strip_rows(rows: list[dict[str, Any]] | None, field: str) -> list[dict[str, Any]] | None:
    """Копия записей без значений поля field (хэши паролей в экспорте без пароля)."""
    if rows is None:
        return None
    return [{**row, field: ""} if isinstance(row, dict) and row.get(field) else row for row in copy.deepcopy(rows)]


def credential_secret_fields(credentials: dict[str, Any]) -> Iterator[tuple[dict, str, str]]:
    """(словарь, ключ, назначение) секретов учётных данных формата {scope: {default_iid, items}}."""
    for section in credentials.values() if isinstance(credentials, dict) else ():
        for item in _items(section, "items"):
            yield item, "secret", CREDENTIAL_SECRET


def rewrap_credentials(credentials: dict[str, Any], source: secrets.SecretBox | None,
                       target: secrets.SecretBox | None, report: list[str] | None = None) -> dict[str, Any]:
    """Копия учётных данных с секретами под ключом target (None - секреты вырезаются).

    Нераскрываемый секрет очищается с записью в report.
    """
    data = copy.deepcopy(credentials) if isinstance(credentials, dict) else {}
    for container, key, purpose in credential_secret_fields(data):
        value = container.get(key)
        if not isinstance(value, str) or not value:
            continue
        if source is None or target is None:
            container[key] = ""
            continue
        try:
            container[key] = source.rewrap(value, purpose, target)
        except secrets.SecretError as exc:
            container[key] = ""
            if report is not None:
                report.append(exc.message)
    return data


def rewrap_tool_value(value: Any, purpose: str, source: secrets.SecretBox | None,
                      target: secrets.SecretBox | None) -> Any:
    """Значение инструмента: секрет перешифровывается, без target - удаляется."""
    if isinstance(value, dict) and set(value) == {TOOL_SECRET_KEY}:
        stored = value[TOOL_SECRET_KEY]
        if target is None or source is None or not stored:
            return {TOOL_SECRET_KEY: ""}
        return {TOOL_SECRET_KEY: source.rewrap(stored, purpose, target)}
    return value
