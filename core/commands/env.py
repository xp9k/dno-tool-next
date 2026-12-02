"""Окружение исполнителей команд: настройки SSH и учётные данные хостов.

Исполнители обращаются к глобальному `config.app.ssh.*` и к учётным данным. Настройки
читаются через SettingsStore ядра (кэш до следующей записи настроек), учётные данные -
через CredentialStore: правка действует на следующее подключение.

Состояние (хранилища и кэш) принадлежит runtime (core/context.py): в службе у системного и у
каждого пользовательского runtime оно своё. Ядро при запуске вызывает
`configure(settings_store, credentials)`. Без него (тесты отдельных модулей) берутся значения по
умолчанию и учётных данных нет.
"""

from __future__ import annotations

import copy
import threading
from typing import Any

from core import context
from core.storage.settings import DEFAULTS

# Таймаут шага по умолчанию: значение
# аргументов по умолчанию, вызовы из оркестратора всегда передают свой.
DEFAULT_COMMAND_TIMEOUT = 30


class RunEnv:
    """Хранилища настроек и учётных данных одного runtime и кэш документа настроек."""

    def __init__(self) -> None:
        self.lock = threading.Lock()
        self.store: Any = None
        self.credentials: Any = None
        self.cache_key: Any = None
        self.cache: dict[str, Any] | None = None


def _env() -> RunEnv:
    return context.current().state("run_env", RunEnv)


def configure(settings_store: Any, credentials: Any = None) -> None:
    """Подключить хранилища настроек (SettingsStore) и учётных данных (CredentialStore).

    Без credentials учётные данные читаются из той же базы, что и настройки.
    """
    if credentials is None and settings_store is not None:
        from core.storage.credentials import CredentialStore

        credentials = CredentialStore(settings_store.database)
    env = _env()
    with env.lock:
        env.store = settings_store
        env.credentials = credentials
        env.cache_key = None
        env.cache = None


def _raw_settings() -> dict[str, Any]:
    """Весь документ настроек (без проверки), кэш до следующей записи."""
    env = _env()
    store = env.store
    if store is None:
        return {}
    key = store.signature()
    with env.lock:
        if env.cache is not None and env.cache_key == key:
            return env.cache
    data = store.document()
    with env.lock:
        env.cache_key, env.cache = key, data
    return data


def ui_settings() -> dict[str, Any]:
    """Проверенные разделы настроек (как ui_settings хранилища)."""
    store = _env().store
    if store is None:
        return copy.deepcopy(DEFAULTS)
    return store.ui_settings()


def resolve_credential(credential_iid: str | None) -> tuple[str | None, str | None]:
    """Логин и пароль хоста.

    Свои учётные данные хоста, иначе учётные данные по умолчанию, иначе (None, None):
    вызывающий подставляет root.
    """
    store = _env().credentials
    if store is None:
        return (None, None)
    return store.resolve(credential_iid, "hosts")


class _Section:
    """Раздел настроек с доступом через атрибуты, значения читаются при каждом обращении."""

    def __init__(self, name: str) -> None:
        self._name = name

    def __getattr__(self, key: str) -> Any:
        section = ui_settings().get(self._name)
        if isinstance(section, dict) and key in section:
            return section[key]
        default = DEFAULTS.get(self._name)
        if isinstance(default, dict) and key in default:
            return default[key]
        raise AttributeError(f"{self._name}.{key}")


class _App:
    ssh = _Section("ssh")
    network = _Section("network")
    execution = _Section("execution")


class _Config:
    """Доступ `config.app.<раздел>.<ключ>` для исполнителей."""

    app = _App()


config = _Config()
