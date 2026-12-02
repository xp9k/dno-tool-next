"""Настройки веб-сервера управления: раздел настроек `web` и пользователи (таблица `web_users`).

Пароли пользователей хранятся необратимым хэшем (core.secrets.hash_password, столбец
`password_hash`, core/web/tables.py), пароль служебной записи LDAP - через core.secrets.
Окну пароли не отдаются: вместо них маска, маска при сохранении оставляет прежний пароль.
Неизвестные поля раздела сохраняются.
"""

from __future__ import annotations

import logging
from dataclasses import asdict, dataclass, field
from typing import Any

from core import secrets
from core.storage.secret_fields import LDAP_BIND_PASSWORD
from core.errors import Invalid, StorageError
from core.web import tables
from core.web.ldap_config import WebLdapConfig, normalize_ldap_config, validate_ldap_config
from core.web.urls import normalize_public_web_url

log = logging.getLogger(__name__)

PASSWORD_MASK = secrets.SECRET_MASK
TLS_MODES = ("off", "generated", "custom")


@dataclass
class WebUser:
    username: str
    password: str = ""  # хэш scrypt$... или пусто


@dataclass
class WebConfig:
    enabled: bool = False
    host: str = "0.0.0.0"
    port: int = 8765
    public_url: str = ""
    tls_mode: str = "off"
    tls_cert_path: str = ""
    tls_key_path: str = ""
    tls_names: list = field(default_factory=list)
    users: list = field(default_factory=list)  # list[WebUser]
    ldap: WebLdapConfig = field(default_factory=WebLdapConfig)
    job_ttl_minutes: int = 30
    rfb_thread_count: int = 4  # потоки моста удалённого экрана (1..64)


def _load_ldap(raw: Any) -> WebLdapConfig:
    """LDAP из настроек: испорченное поле не мешает остальным настройкам веба."""
    if not isinstance(raw, dict):
        return normalize_ldap_config(raw, strict=False)
    data = dict(raw)
    secret = data.get("bind_password", "")
    if isinstance(secret, str) and secret:
        plain = secrets.reveal_or_empty(secret, LDAP_BIND_PASSWORD)
        if not plain:
            log.warning("Настройки LDAP: не удалось расшифровать пароль служебной записи")
        data["bind_password"] = plain
    return normalize_ldap_config(data, strict=False)


def load_web_config(store: Any) -> WebConfig:
    """Раздел `web` и пользователи хранилища настроек (SettingsStore); повреждённые поля -
    значения по умолчанию, без записи."""
    document = store.document()
    raw = document.get("web") if isinstance(document.get("web"), dict) else {}
    cfg = WebConfig()
    if isinstance(raw.get("enabled"), bool):
        cfg.enabled = raw["enabled"]
    if isinstance(raw.get("host"), str) and raw["host"].strip():
        cfg.host = raw["host"].strip()
    if type(raw.get("port")) is int and 1 <= raw["port"] <= 65535:
        cfg.port = raw["port"]
    try:
        cfg.public_url = normalize_public_web_url(raw.get("public_url", ""))
    except ValueError:
        log.warning("Некорректный внешний URL веб-сервера сброшен")
    if raw.get("tls_mode") in TLS_MODES:
        cfg.tls_mode = raw["tls_mode"]
    for key in ("tls_cert_path", "tls_key_path"):
        if isinstance(raw.get(key), str):
            setattr(cfg, key, raw[key])
    if isinstance(raw.get("tls_names"), list):
        cfg.tls_names = [str(name) for name in raw["tls_names"] if isinstance(name, str)]
    try:
        rows = tables.read_rows(store.database)
    except StorageError:
        rows = []
    # Только хэш: другие значения не дают войти.
    cfg.users = [WebUser(row["username"], row["password_hash"] if secrets.is_password_hash(row["password_hash"]) else "")
                 for row in rows]
    cfg.ldap = _load_ldap(raw.get("ldap"))
    if type(raw.get("job_ttl_minutes")) is int and raw["job_ttl_minutes"] >= 0:
        cfg.job_ttl_minutes = raw["job_ttl_minutes"]
    if type(raw.get("rfb_thread_count")) is int and 1 <= raw["rfb_thread_count"] <= 64:
        cfg.rfb_thread_count = raw["rfb_thread_count"]
    return cfg


def has_web_accounts(cfg: WebConfig) -> bool:
    """Войти есть кому: локальные пользователи с паролем или включён LDAP."""
    return any(user.username and user.password for user in cfg.users) or bool(cfg.ldap.enabled)


def masked_settings(cfg: WebConfig) -> dict[str, Any]:
    """Настройки для окна: пароли - маска или пусто."""
    data = asdict(cfg)
    for user in data["users"]:
        user["password"] = PASSWORD_MASK if user["password"] else ""
    data["ldap"]["bind_password"] = PASSWORD_MASK if data["ldap"]["bind_password"] else ""
    return data


def merge_settings(current: WebConfig, changes: dict[str, Any]) -> WebConfig:
    """Проверить изменения окна поверх текущих настроек; ошибка - Invalid без записи."""
    if not isinstance(changes, dict):
        raise Invalid("Настройки веб-сервера - объект")
    data = asdict(current)
    old_passwords = {user.username: user.password for user in current.users}
    for key in ("enabled", "host", "port", "public_url", "tls_mode", "tls_cert_path", "tls_key_path", "tls_names",
                "job_ttl_minutes", "rfb_thread_count"):
        if key in changes:
            data[key] = changes[key]
    if type(data["enabled"]) is not bool:
        raise Invalid("enabled: требуется bool")
    if not isinstance(data["host"], str) or not data["host"].strip():
        raise Invalid("Укажите адрес привязки")
    data["host"] = data["host"].strip()
    if type(data["port"]) is not int or not 1 <= data["port"] <= 65535:
        raise Invalid("Порт: целое 1..65535")
    try:
        data["public_url"] = normalize_public_web_url(data["public_url"])
    except ValueError as error:
        raise Invalid(f"Внешний URL: {error}") from None
    if data["tls_mode"] not in TLS_MODES:
        raise Invalid("Режим HTTPS: off, generated или custom")
    if not isinstance(data["tls_names"], list) or not all(isinstance(n, str) for n in data["tls_names"]):
        raise Invalid("Имена сертификата - список строк")
    if type(data["job_ttl_minutes"]) is not int or data["job_ttl_minutes"] < 0:
        raise Invalid("Срок хранения заданий: неотрицательное целое")
    if type(data["rfb_thread_count"]) is not int or not 1 <= data["rfb_thread_count"] <= 64:
        raise Invalid("Потоки RFB-моста: целое 1..64")
    if "users" in changes:
        if not isinstance(changes["users"], list):
            raise Invalid("users - список")
        users = []
        seen = set()
        for entry in changes["users"]:
            if not isinstance(entry, dict):
                raise Invalid("Пользователь - объект {username, password}")
            username = str(entry.get("username") or "").strip()
            password = entry.get("password", "")
            if not username:
                continue
            if username in seen:
                raise Invalid(f"Пользователь «{username}» повторяется")
            seen.add(username)
            if not isinstance(password, str):
                raise Invalid("Пароль - строка")
            if password == PASSWORD_MASK:
                password = old_passwords.get(username, "")
            elif password:
                password = secrets.hash_password(password)
            users.append({"username": username, "password": password})
        data["users"] = users
    if "ldap" in changes:
        ldap = dict(changes["ldap"]) if isinstance(changes["ldap"], dict) else None
        if ldap is None:
            raise Invalid("ldap - объект")
        if ldap.get("bind_password") == PASSWORD_MASK:
            ldap["bind_password"] = current.ldap.bind_password
        try:
            ldap_cfg = normalize_ldap_config(ldap, strict=True)
            if ldap_cfg.enabled:
                validate_ldap_config(ldap_cfg)
        except ValueError as error:
            raise Invalid(f"LDAP: {error}") from None
        data["ldap"] = asdict(ldap_cfg)
    result = WebConfig(**{key: value for key, value in data.items() if key not in ("users", "ldap")})
    result.users = [WebUser(**user) for user in data["users"]]
    result.ldap = normalize_ldap_config(data["ldap"], strict=False)
    if result.tls_mode == "custom" and (not result.tls_cert_path or not result.tls_key_path):
        raise Invalid("Для своего сертификата укажите файлы сертификата и ключа")
    return result


def section_document(cfg: WebConfig, existing: dict[str, Any]) -> dict[str, Any]:
    """Раздел для записи: поля веб-сервера поверх прежнего раздела (без пользователей: они в
    таблице), пароль LDAP защищён."""
    data = dict(existing) if isinstance(existing, dict) else {}
    plain = asdict(cfg)
    plain.pop("users")
    plain["ldap"]["bind_password"] = secrets.protect(cfg.ldap.bind_password or "", LDAP_BIND_PASSWORD)
    data.update(plain)
    data.pop("users", None)
    return data


def save_web_config(store: Any, cfg: WebConfig) -> None:
    """Записать раздел `web` и пользователей одной транзакцией (событие настроек `web`)."""
    rows = [{"username": user.username, "password_hash": user.password} for user in cfg.users]
    store.replace_section("web", section_document(cfg, store.document().get("web")), "web",
                          also=lambda conn: tables.write_rows(conn, rows))
