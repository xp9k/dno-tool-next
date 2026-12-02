"""Проверка полей хоста, общая для ядра и клиента.

Поля хоста - только из HOST_FIELD_ORDER (у каждого свой тип), другие поля не принимаются.
Адрес обязателен, порт 1..65535, MAC в виде XX:XX:XX:XX:XX:XX или XX-XX-XX-XX-XX-XX.
Значение null равносильно отсутствию поля.
"""

from __future__ import annotations

import re
from typing import Any

MAC_PATTERN = re.compile(
    r"^([0-9A-Fa-f]{2}:){5}[0-9A-Fa-f]{2}$|^([0-9A-Fa-f]{2}-){5}[0-9A-Fa-f]{2}$"
)

# Хост удалённой ноды в API оператора: «<iid хоста>@<iid ноды>». Статусы, миниатюры,
# сведения, задания и функции принимают такой идентификатор наравне с iid локального хоста.
NODE_REF_SEPARATOR = "@"


def node_host_ref(node_iid: str, host_iid: str) -> str:
    return f"{host_iid}{NODE_REF_SEPARATOR}{node_iid}"


def split_host_ref(ref: str) -> tuple[str | None, str]:
    """(iid ноды, iid хоста) для хоста ноды, (None, ref) для локального."""
    host, separator, node = ref.rpartition(NODE_REF_SEPARATOR)
    if not separator or not host or not node:
        return None, ref
    return node, host


# Поля хоста в порядке хранения и выдачи (столбцы таблицы hosts).
HOST_FIELD_ORDER = (
    "iid",
    "name",
    "host",
    "port",
    "credential_iid",
    "mac_address",
    "vnc_port",
    "thumbnail_backend",
    "use_sudo",
    "locale",
)
# Допустимые значения полей-перечислений.
THUMBNAIL_BACKENDS = ("veyon", "vnc")
# Поля, которые нельзя удалить через PATCH.
REQUIRED_FIELDS = ("name", "host")
# Идентификатор задаёт только ядро.
IMMUTABLE_FIELDS = ("iid",)


def _is_port(value: Any) -> bool:
    return not isinstance(value, bool) and isinstance(value, int) and 1 <= value <= 65535


def unknown_host_fields(data: dict) -> list[str]:
    """Поля хоста, которых нет в HOST_FIELD_ORDER (в порядке словаря)."""
    return [str(key) for key in data if key not in HOST_FIELD_ORDER]


def validate_host(data: Any) -> str | None:
    """Вернуть текст ошибки или None, если хост корректен."""
    if not isinstance(data, dict):
        return "Данные хоста должны быть объектом"
    unknown = unknown_host_fields(data)
    if unknown:
        return f"Поле {unknown[0]} не поддерживается"
    name = data.get("name")
    if not isinstance(name, str):
        return "Поле name обязательно и должно быть строкой"
    host = data.get("host")
    if not isinstance(host, str) or not host.strip():
        return "Адрес хоста не может быть пустым"
    if any(ch.isspace() for ch in host.strip()):
        return f"Адрес хоста содержит пробел: {host!r}"
    port = data.get("port")
    if port is not None and not _is_port(port):
        return f"Недопустимый порт: {port!r}"
    mac = data.get("mac_address")
    if mac is not None:
        if not isinstance(mac, str) or (mac and not MAC_PATTERN.match(mac)):
            return f"Недопустимый MAC-адрес: {mac!r}"
    iid = data.get("iid")
    if iid is not None and (not isinstance(iid, str) or not iid):
        return "iid должен быть непустой строкой"
    credential = data.get("credential_iid")
    if credential is not None and (not isinstance(credential, str) or not credential):
        return "credential_iid должен быть непустой строкой"
    vnc_port = data.get("vnc_port")
    if vnc_port is not None and not _is_port(vnc_port):
        return f"Недопустимый порт VNC: {vnc_port!r}"
    backend = data.get("thumbnail_backend")
    if backend is not None and backend not in THUMBNAIL_BACKENDS:
        return f"Неизвестный источник миниатюр: {backend!r}"
    use_sudo = data.get("use_sudo")
    if use_sudo is not None and not isinstance(use_sudo, bool):
        return "use_sudo должен быть true или false"
    locale = data.get("locale")
    if locale is not None and not isinstance(locale, str):
        return "locale должен быть строкой"
    return None


def validate_folder_name(name: Any) -> str | None:
    """Имя папки: непустая строка без перевода строки."""
    if not isinstance(name, str) or not name.strip():
        return "Имя папки не может быть пустым"
    if "\n" in name or "\r" in name:
        return "Имя папки не может содержать перевод строки"
    return None
