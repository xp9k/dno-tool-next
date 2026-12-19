"""Мастер настройки: снимок данных при открытии и сохранение черновика на «Готово».

Мастер работает с черновиком: дерево хостов, задачи, учётные данные, настройки Veyon и
VNC живут в окне до «Готово». Снимок фиксирует ревизии списков и отпечаток
подключения (разделы ssh и veyon, учётные данные хостов); сохранение отказывает, если они
изменились с открытия мастера, иначе черновик затёр бы чужие изменения. Всё
проверяется до первой записи; при сбое записи уже записанное возвращается.
"""

from __future__ import annotations

import copy
import hashlib
import json
import logging
import os
from typing import Any

from core.commands.schema import validate_command_tree
from core.commands.task_tables import TaskCleaner
from core.errors import Conflict, Invalid

log = logging.getLogger(__name__)

# Разделы настроек, от которых зависит смысл черновика (порты, ключ Veyon, сервер VNC).
SETUP_SECTIONS = ("ssh", "veyon", "vnc")
CHANGED_SETTINGS = "Настройки подключения изменились. Откройте мастер заново."
VEYON_KEYS = ("key_name", "webapi_url", "transport", "webapi_connection_limit", "server_port")


def settings_fingerprint(document: dict[str, Any], credentials: Any = None) -> str:
    """Отпечаток подключения: разделы SETUP_SECTIONS и учётные данные хостов (как хранятся,
    CredentialStore.export); меняется при любой их правке."""
    payload = {name: document.get(name) for name in SETUP_SECTIONS}
    payload["credentials"] = credentials
    return hashlib.sha256(json.dumps(payload, sort_keys=True, ensure_ascii=False).encode("utf-8")).hexdigest()


def apply_host_credentials(tree: list[dict[str, Any]], assignments: dict[str, str]) -> list[dict[str, Any]]:
    """Копия дерева (формат API) с назначенными учётными данными хостов.

    Пустой iid - наследовать учётные данные по умолчанию (свои у записи снимаются).
    Исключение sudo записи не меняется. Хостов, которых в дереве уже нет, нет и тут.
    """
    result = copy.deepcopy(tree)

    def walk(nodes: list[dict[str, Any]]) -> None:
        for node in nodes:
            if node.get("kind") == "host":
                host = node.get("host") or {}
                if host.get("iid") in assignments:
                    credential = assignments[host["iid"]]
                    if credential:
                        host["credential_iid"] = credential
                    else:
                        host.pop("credential_iid", None)
            else:
                walk(node.get("children") or [])

    walk(result)
    return result


class SetupService:
    def __init__(self, runtime: Any) -> None:
        self._runtime = runtime

    def status(self) -> dict[str, Any]:
        """Первый запуск: в базе нет ни списка хостов, ни задач."""
        db = self._runtime.db
        from core.commands.task_tables import has_tasks
        from core.storage.host_tables import has_hosts

        hosts = has_hosts(db)
        commands = has_tasks(db)
        return {"hosts_file": hosts, "commands_file": commands, "first_run": not hosts and not commands}

    def ssh_public_key(self, name: str) -> dict[str, Any]:
        """Открытый ключ выбранной пары (шаг «SSH-ключи»).

        Берётся существующий закрытый ключ; недостающий открытый файл создаётся из
        закрытого (только если его нет), существующий должен ему соответствовать.
        """
        from core.commands.executor_base import get_default_key_path, load_private_key
        from core.services import ssh_keys
        from core.services.ssh_keys import ssh_dir

        if name and (os.path.basename(name) != name or name in (".", "..")):
            raise Invalid("Недопустимое имя ключа")
        if ssh_keys.uses_core_store():
            return self._core_public_key(name or ssh_keys.default_key_name())
        private = str(ssh_dir() / name) if name else get_default_key_path()
        result: dict[str, Any] = {"ok": False, "path": private, "public_key": "", "error": ""}
        if not os.path.isfile(private):
            result["error"] = "Закрытый SSH-ключ отсутствует. Добавьте существующий ключ перед продолжением."
            return result
        try:
            key = load_private_key(private)
        except Exception as error:  # noqa: BLE001 - причина показывается окну
            result["error"] = str(error) or "Не удалось прочитать закрытый SSH-ключ."
            return result
        if key is None:
            result["error"] = "Не удалось прочитать закрытый SSH-ключ."
            return result
        public = private + ".pub"
        derived = f"{key.get_name()} {key.get_base64()}"
        try:
            if not os.path.lexists(public):
                try:
                    with open(public, "x", encoding="utf-8") as stream:
                        stream.write(derived + "\n")
                except FileExistsError:
                    pass
            with open(public, encoding="utf-8") as stream:
                value = stream.read().strip()
        except OSError as error:
            result["error"] = str(error)
            return result
        if " ".join(value.split()[:2]) != derived:
            result["error"] = "Открытый SSH-ключ не соответствует закрытому. Исправьте пару ключей."
            return result
        result.update(ok=True, public_key=value)
        return result

    @staticmethod
    def _core_public_key(name: str) -> dict[str, Any]:
        """Открытый ключ ключа хранилища ядра (база): путь - обозначение ключа, файла нет."""
        from core.commands.executor_base import load_private_key_text
        from core.services import ssh_keys

        result: dict[str, Any] = {"ok": False, "path": str(ssh_keys.ssh_dir() / (name or "id_ed25519")),
                                  "public_key": "", "error": ""}
        text = ssh_keys.private_key_text(name)
        if not text:
            result["error"] = "Закрытый SSH-ключ отсутствует. Добавьте существующий ключ перед продолжением."
            return result
        try:
            key = load_private_key_text(text)
        except Exception as error:  # noqa: BLE001 - причина показывается окну
            result["error"] = str(error) or "Не удалось прочитать закрытый SSH-ключ."
            return result
        if key is None:
            result["error"] = "Не удалось прочитать закрытый SSH-ключ."
            return result
        public = ssh_keys.public_key_line(name) or f"{key.get_name()} {key.get_base64()}"
        if " ".join(public.split()[:2]) != f"{key.get_name()} {key.get_base64()}":
            result["error"] = "Открытый SSH-ключ не соответствует закрытому. Исправьте пару ключей."
            return result
        result.update(ok=True, public_key=public)
        return result

    def snapshot(self) -> dict[str, Any]:
        runtime = self._runtime
        revision, tree = runtime.store.snapshot()
        commands = runtime.commands.snapshot()
        settings = runtime.settings_store
        veyon = settings.veyon_settings()
        return {
            "hosts_revision": revision,
            "hosts": tree,
            "commands_revision": commands["revision"],
            "commands": commands["tasks"],
            "credentials": runtime.credentials.public("hosts"),
            "veyon": {key: veyon[key] for key in VEYON_KEYS},
            "vnc": settings.vnc(),
            "fingerprint": self._fingerprint(),
            "default_key_path": self._default_key_path(),
            "packages": self._packages(),
            **self.status(),
        }

    def _fingerprint(self) -> str:
        runtime = self._runtime
        return settings_fingerprint(runtime.settings_store.document(), runtime.credentials.export("hosts"))

    @staticmethod
    def _packages() -> dict[str, Any]:
        """Встроенные пакеты шага «Пакеты» и их зависимости."""
        from core.setup.package_list import EXTRA_PACKAGES, PACKAGE_DEPENDENCIES

        return {"extra": list(EXTRA_PACKAGES), "dependencies": {k: list(v) for k, v in PACKAGE_DEPENDENCIES.items()}}

    @staticmethod
    def _default_key_path() -> str:
        from core.commands.executor_base import get_default_key_path

        return get_default_key_path()

    def commit(self, body: dict[str, Any]) -> dict[str, Any]:
        runtime = self._runtime
        settings = runtime.settings_store
        credential_store = runtime.credentials
        store = runtime.store
        commands_store = runtime.commands

        # 1. Ничего не поменялось с открытия мастера.
        if self._fingerprint() != body.get("fingerprint"):
            raise Invalid(CHANGED_SETTINGS)
        if store.revision != body.get("hosts_revision"):
            raise Conflict("Список хостов изменился с открытия мастера. Откройте мастер заново.", store.revision)
        current_commands = commands_store.snapshot()
        if current_commands["revision"] != body.get("commands_revision"):
            raise Conflict("Список задач изменился с открытия мастера. Откройте мастер заново.",
                           current_commands["revision"])

        # 2. Проверка всего черновика до первой записи.
        credentials = body.get("credentials") or {}
        items = credentials.get("items")
        if not isinstance(items, list):
            raise Invalid("Нужен список учётных данных")
        default_iid = str(credentials.get("default_iid") or "")
        if any(not isinstance(item, dict) or not item.get("iid") for item in items):
            raise Invalid("Учётные данные черновика должны быть объектами с iid")
        known = {str(item.get("iid")) for item in items}
        assignments = body.get("credential_assignments") or {}
        if not isinstance(assignments, dict):
            raise Invalid("Назначения учётных данных - объект")
        after_default = str(body.get("after_default_credential") or "")
        if after_default:
            # Учётные данные «после подготовки» становятся учётными данными по умолчанию,
            # подготовленные хосты их наследуют.
            if after_default not in known:
                raise Invalid("Учётные данные после подготовки не найдены")
            default_iid = after_default
            assignments = {iid: ("" if value == after_default else value) for iid, value in assignments.items()}
        if default_iid and default_iid not in known:
            raise Invalid("Учётные данные по умолчанию не найдены")
        if set(map(str, assignments.values())) - known - {""}:
            raise Invalid("Учётные данные для подготовленных хостов не найдены")
        hosts = body.get("hosts")
        if not isinstance(hosts, list):
            raise Invalid("Нужно дерево хостов")
        hosts = apply_host_credentials(hosts, {str(k): str(v) for k, v in assignments.items()})
        store.validate_tree(hosts, known)
        tasks = body.get("commands")
        try:
            validate_command_tree(tasks)
        except ValueError as error:
            raise Invalid(str(error)) from None
        # Лишние поля задач - до записи, а не на шаге записи задач.
        TaskCleaner(strict=True).tree(tasks)
        veyon = body.get("veyon")
        if veyon is not None:
            if not isinstance(veyon, dict) or set(veyon) - set(VEYON_KEYS):
                raise Invalid("Неизвестные настройки Veyon")
        vnc = body.get("vnc")
        if vnc is not None:
            if not isinstance(vnc, dict):
                raise Invalid("Настройки VNC - объект")
            password = vnc.get("password", "")
            if not isinstance(password, str) or any(char in password for char in ("\0", "\n", "\r")):
                raise Invalid("Некорректный пароль VNC")
            if vnc.get("password_login") is not None and type(vnc.get("password_login")) is not bool:
                raise Invalid("Вход по паролю VNC - да или нет")

        # 3. Запись с возвратом уже записанного при сбое.
        previous_document = copy.deepcopy(settings.raw_document())
        previous_credentials = credential_store.export("hosts")
        _revision, previous_tree = store.snapshot()
        written: list[str] = []
        try:
            written.append("credentials")
            credential_store.replace("hosts", items, default_iid)
            written.append("settings")
            if veyon:
                settings.set_veyon(dict(veyon))
            if vnc is not None:
                settings.set_vnc(port=vnc.get("port"), password=vnc.get("password", ""),
                                 password_login=vnc.get("password_login"))
            # Удалённые учётные данные могли очистить ссылки хостов (ревизия дерева +1):
            # дерево проверено на шаге 1, записывается черновик целиком.
            hosts_revision = store.replace_tree(hosts, None)
            written.append("hosts")
            commands_revision = commands_store.replace(tasks, body.get("commands_revision"))
            written.append("commands")
        except Exception:
            log.exception("Мастер настройки: сохранение не удалось, возврат записанного")
            # Сначала учётные данные: прежнее дерево ссылается на них.
            if "credentials" in written:
                try:
                    credential_store.import_raw("hosts", previous_credentials)
                except Exception:  # noqa: BLE001
                    log.exception("Мастер настройки: учётные данные не возвращены")
            if "hosts" in written or "credentials" in written:
                try:
                    store.replace_tree(previous_tree, None)
                except Exception:  # noqa: BLE001
                    log.exception("Мастер настройки: дерево хостов не возвращено")
            if "settings" in written:
                try:
                    settings.restore_document(previous_document)
                except Exception:  # noqa: BLE001
                    log.exception("Мастер настройки: настройки не возвращены")
            raise
        log.info("Мастер настройки: сохранено (хосты %s, задачи %s)", hosts_revision, commands_revision)
        return {"hosts_revision": hosts_revision, "commands_revision": commands_revision}
