"""Секреты в форматах прежних версий: только для переноса данных.

dno-tool шифровал пароли AES-128-CBC с ключом и IV, зашитыми в код: учётные данные
хостов (`credentials.bundles`) и секреты нод - голый base64, пароли камер (`camera.bundles`)
и LDAP - с префиксом `enc:v1:`. Пароли пользователей веба и пароль VNC лежали открытым
текстом, ключ сервера ноды - открытым base64. Здесь эти значения переводятся в формат
core.secrets, а учётные данные хостов и камер - в записи таблицы учётных данных.
"""

from __future__ import annotations

import base64
import copy
import hashlib
import logging
from typing import Any

from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
from cryptography.hazmat.primitives.padding import PKCS7

from core import secrets

log = logging.getLogger(__name__)

# Ключ прежнего формата (общий с dno-tool): менять нельзя, иначе старые пароли не прочитать.
_HARDCODED_SECRET = b"dno-tool-credential-bundles-2024"
_KEY = hashlib.sha256(_HARDCODED_SECRET).digest()[:16]
_IV = hashlib.sha256(_HARDCODED_SECRET + b"iv").digest()[:16]
LEGACY_PREFIX = "enc:v1:"


def _cipher() -> Cipher:
    return Cipher(algorithms.AES(_KEY), modes.CBC(_IV))


def decrypt_legacy(value: Any) -> str:
    """Пароль прежнего формата (голый base64 или `enc:v1:`) -> открытый; ошибка - пусто."""
    if not isinstance(value, str) or not value:
        return ""
    if value.startswith(LEGACY_PREFIX):
        value = value[len(LEGACY_PREFIX):]
    try:
        data = base64.b64decode(value)
        dec = _cipher().decryptor()
        padded = dec.update(data) + dec.finalize()
        unpadder = PKCS7(128).unpadder()
        return (unpadder.update(padded) + unpadder.finalize()).decode("utf-8")
    except Exception:  # noqa: BLE001 - неверный шифротекст = нет пароля
        return ""


def encrypt_legacy(plaintext: str) -> str:
    """Пароль -> голый base64 прежнего формата (тесты переноса и данные dno-tool)."""
    if not plaintext:
        return ""
    padder = PKCS7(128).padder()
    padded = padder.update(plaintext.encode("utf-8")) + padder.finalize()
    enc = _cipher().encryptor()
    return base64.b64encode(enc.update(padded) + enc.finalize()).decode("ascii")


def _convert(value: Any, purpose: str, report: list[str], label: str) -> str:
    """Значение прежнего формата -> core.secrets."""
    if not isinstance(value, str) or not value:
        return ""
    plain = decrypt_legacy(value)
    if not plain:
        report.append(f"{label}: пароль не расшифрован, пропущен")
        return ""
    return secrets.protect(plain, purpose)


def _convert_bundles(section: dict[str, Any], seen: set[str], report: list[str], label: str) -> dict[str, Any]:
    """Список `bundles` и `default_bundle_iid` раздела -> {default_iid, items}; iid, занятый
    другой областью (seen), заменяется новым с записью в report."""
    import uuid

    from core.storage.secret_fields import CREDENTIAL_SECRET

    items: list[dict[str, str]] = []
    own: dict[str, str] = {}
    for bundle in section.get("bundles") if isinstance(section.get("bundles"), list) else []:
        if not isinstance(bundle, dict):
            continue
        source_iid = str(bundle.get("iid") or "")
        if source_iid and source_iid in own:
            continue
        iid = source_iid or uuid.uuid4().hex
        name = str(bundle.get("description") or "")
        if iid in seen:
            iid = uuid.uuid4().hex
            report.append(f"{label} «{name or bundle.get('login') or ''}»: идентификатор занят, ссылки на них сняты")
        seen.add(iid)
        if source_iid:
            own[source_iid] = iid
        items.append({"iid": iid, "name": name, "login": str(bundle.get("login") or ""),
                      "secret": _convert(bundle.get("password"), CREDENTIAL_SECRET, report,
                                         f"{label} «{name or bundle.get('login') or ''}»")})
    default = str(section.get("default_bundle_iid") or "")
    # Ссылка по умолчанию на запись с заменённым iid не переносится, как и ссылки камер.
    return {"default_iid": default if own.get(default) == default else "", "items": items}


def convert_credentials(document: dict[str, Any]) -> tuple[dict[str, Any] | None, list[str]]:
    """Учётные данные из settings.json dno-tool: хостов (`credentials.bundles`,
    `default_bundle_iid`) и камер (`camera.bundles`, `camera.default_bundle_iid`) ->
    {"hosts"|"cameras": {default_iid, items: [{iid, name, login, secret}]}} с секретами
    core.secrets; нет ни одного раздела - None. Второе значение - предупреждения."""
    report: list[str] = []
    result: dict[str, Any] = {}
    seen: set[str] = set()
    for scope, key, label in (("hosts", "credentials", "Учётные данные"),
                              ("cameras", "camera", "Учётные данные камер")):
        section = document.get(key)
        if not isinstance(section, dict):
            continue
        if scope == "cameras" and "bundles" not in section and "default_bundle_iid" not in section:
            continue
        result[scope] = _convert_bundles(section, seen, report, label)
    return (result or None), report


def rename_host_fields(nodes: Any) -> Any:
    """Дерево hosts.json dno-tool: `credential_bundle_iid` -> `credential_iid` (на месте)."""
    for node in nodes if isinstance(nodes, list) else []:
        if not isinstance(node, dict):
            continue
        if "name" in node and "host" in node:
            if "credential_bundle_iid" in node:
                value = node.pop("credential_bundle_iid")
                node.setdefault("credential_iid", value)
            continue
        for value in node.values():
            rename_host_fields(value)
    return nodes


def convert_settings(document: dict[str, Any]) -> tuple[dict[str, Any], list[str]]:
    """Документ settings.json dno-tool -> параметры с секретами в формате core.secrets.

    Возвращает новый документ без учётных данных хостов (их переводит convert_credentials)
    и предупреждения для отчёта. Учётные данные и дерево камер раздела camera остаются: их
    забирает take_cameras (core/migration). Чужие поля не трогаются.
    """
    from core.storage.secret_fields import (
        LDAP_BIND_PASSWORD,
        NODE_ACCESS_SECRET as ACCESS_SECRET,
        NODE_PRIVATE_KEY as PRIVATE_KEY,
        NODE_RECORD_SECRET as RECORD_SECRET,
        VNC_PASSWORD,
    )

    data = copy.deepcopy(document)
    data.pop("credentials", None)
    report: list[str] = []
    nodes = data.get("nodes")
    if isinstance(nodes, dict):
        if nodes.get("access_secret"):
            nodes["access_secret"] = _convert(nodes["access_secret"], ACCESS_SECRET, report, "Ключ доступа ноды")
        key = nodes.get("private_key")
        if isinstance(key, str) and key:
            nodes["private_key"] = secrets.protect(key, PRIVATE_KEY)
        for record in nodes.get("nodes") or []:
            if isinstance(record, dict) and record.get("secret"):
                record["secret"] = _convert(record["secret"], RECORD_SECRET, report,
                                            f"Нода «{record.get('name') or record.get('host') or ''}»")
    web = data.get("web")
    if isinstance(web, dict):
        ldap = web.get("ldap")
        if isinstance(ldap, dict) and ldap.get("bind_password"):
            ldap["bind_password"] = _convert(ldap["bind_password"], LDAP_BIND_PASSWORD, report, "Пароль LDAP")
        for user in web.get("users") or []:
            if isinstance(user, dict):
                password = user.get("password")
                if isinstance(password, str) and password and not secrets.is_password_hash(password):
                    user["password"] = secrets.hash_password(password)
    veyon = data.get("veyon")
    if isinstance(veyon, dict):
        # Общие параметры VNC dno-tool хранил в разделе veyon; здесь у них свой раздел vnc.
        # Выбранный сервер VNC не переносится: сервер определяется на самом хосте.
        veyon.pop("vnc_server", None)
        # Способ вызова функций dno-tool: только принудительный veyon-cli остаётся выбором,
        # WebAPI заменяет прямое подключение (способ по умолчанию).
        if veyon.pop("feature_transport", None) == "cli":
            veyon["transport"] = "cli"
        vnc = {new: veyon.pop(old) for old, new in (("vnc_port", "port"), ("vnc_password", "password"))
               if old in veyon}
        if "password" in vnc:
            password = vnc["password"]
            vnc["password"] = secrets.protect(password, VNC_PASSWORD) if isinstance(password, str) and password else ""
        if vnc:
            data["vnc"] = vnc
        if not veyon:
            data.pop("veyon")
    return data, report
