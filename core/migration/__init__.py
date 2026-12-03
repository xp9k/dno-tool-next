"""Перенос данных в базу: файлы dno-tool, другая база программы, архив.

Источники:
- каталог с `settings.json`, `hosts.json`, `commands.json` dno-tool: секреты dno-tool переводятся в core.secrets
  (legacy_secrets), учётные данные хостов из settings.json - в записи учётных данных,
  поле хоста `credential_bundle_iid` - в `credential_iid`, пользовательские панели
  (`custom_toolbar` settings.json) - в таблицы панелей; раздел `camera`: учётные данные
  камер (`bundles`, `default_bundle_iid`) - в записи учётных данных камер, дерево камер
  (`cameras`, `camera_ids`, `camera_bundles`) - в таблицу камер (take_cameras); записи нод
  (`nodes.nodes`), пользователи веба (`web.users`), списки пингера (`network.pinger_*`),
  порты сканера (`network.ports`) и подписи карты (`network.topology_node_names`) - в свои
  таблицы (take_records);
- `data.db` другой копии программы (каталог данных или сам файл): секреты
  перешифровываются ключом текущего хранилища (ключ источника - `core/secret.key` рядом).

Режимы по видам данных: `replace` - заменить, `merge` - добавить (хосты с новыми
адресами, задачи слиянием по iid, настройки и учётные данные - только отсутствующие),
`missing` - перенести, только если таких данных ещё нет, `skip` - не переносить.
Учётные данные, камеры, ноды, пользователи веба, списки окон и ключи SSH ядра идут вместе с
настройками; учётные данные пишутся раньше хостов и камер: те ссылаются на них.
Поля хостов и задач, которых нет в схеме, ссылки на отсутствующие учётные данные и кнопки
панелей без задачи отбрасываются с записью в отчёт. Панели идут вместе с задачами (режим
«commands») и пишутся после них: кнопки ссылаются на задачи. Источник не меняется. Всё пишется одной транзакцией.
"""

from __future__ import annotations

import json
import logging
import re
import uuid
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from core import secrets
from core.errors import Invalid, StorageError
from core.migration.legacy_secrets import convert_credentials, convert_settings, rename_host_fields
from core.storage.db import Database
from core.storage.secret_fields import (CORE_SSH_KEY, NODE_RECORD_SECRET, rewrap_credentials, rewrap_rows,
                                        rewrap_settings)
from protocol import paths

log = logging.getLogger(__name__)

ITEMS = ("settings", "hosts", "commands")
MODES = ("replace", "merge", "missing", "skip")
KIND_FILES = "files"
KIND_DATABASE = "database"
_MAX_FILE = 64 * 1024 * 1024


@dataclass
class SourceData:
    """Прочитанный источник: данные по видам и ошибки чтения.

    credentials - {scope: {default_iid, items: [{iid, name, login, secret}]}} с секретами
    под ключом текущего хранилища.
    """

    kind: str
    source: str
    settings: dict[str, Any] | None = None
    credentials: dict[str, Any] | None = None
    hosts: list[Any] | None = None
    commands: list[Any] | None = None
    # Пользовательские панели (формат toolbar.json).
    toolbar: list[Any] | None = None
    # Камеры (формат cameras.json, core/cameras/tables.py); None - камер в источнике нет.
    cameras: list[Any] | None = None
    # Записи нод (nodes.json), пользователи веба (web_users.json), списки окон (lists.json:
    # только списки, которые есть в источнике), ключи SSH ядра (ssh_keys.json); None - нет.
    nodes: list[Any] | None = None
    web_users: list[Any] | None = None
    lists: dict[str, Any] | None = None
    ssh_keys: list[Any] | None = None
    errors: dict[str, str] = field(default_factory=dict)
    warnings: list[str] = field(default_factory=list)
    # Файлы dno-tool по видам данных (только источник-каталог): клиент может удалить их после переноса.
    files: dict[str, str] = field(default_factory=dict)

    def item(self, name: str) -> Any:
        return getattr(self, name)


def _read_json(path: Path) -> Any:
    if path.stat().st_size > _MAX_FILE:
        raise ValueError("файл слишком большой")
    return json.loads(path.read_bytes().decode("utf-8-sig"))


def take_toolbar(settings: dict[str, Any]) -> list[Any] | None:
    """Убрать из параметров settings.json раздел custom_toolbar; вернуть его панели (None - нет)."""
    section = settings.pop("custom_toolbar", None)
    if isinstance(section, dict) and isinstance(section.get("panels"), list):
        return section["panels"]
    return None


# Поля раздела camera settings.json dno-tool, которые не являются параметрами: учётные
# данные и дерево камер (переносятся в свои таблицы) и снятые настройки прежних версий.
_LEGACY_CAMERA_FIELDS = ("bundles", "default_bundle_iid", "camera_bundles", "cameras", "camera_ids",
                         "retention_days", "login", "password")


def take_cameras(settings: dict[str, Any]) -> list[Any] | None:
    """Убрать из раздела camera settings.json учётные данные и дерево камер; вернуть камеры
    в формате cameras.json (дерева нет - None).

    Камера без идентификатора в `camera_ids` получает uuid5 от «dno-tool/camera/» и ключа
    «адрес::кабинет::камера»: так же его выводил dno-tool, и ссылки `camera_bundles` совпадают.
    """
    from uuid import NAMESPACE_URL, uuid5

    camera = settings.get("camera")
    if not isinstance(camera, dict):
        return None
    removed = {key: camera.pop(key) for key in _LEGACY_CAMERA_FIELDS if key in camera}
    tree = removed.get("cameras")
    if not isinstance(tree, dict):
        return None
    ids = removed.get("camera_ids") if isinstance(removed.get("camera_ids"), dict) else {}
    links = removed.get("camera_bundles") if isinstance(removed.get("camera_bundles"), dict) else {}
    rows: list[dict[str, str]] = []
    for address, cabinets in tree.items():
        if not isinstance(address, str) or not isinstance(cabinets, dict):
            continue
        for cabinet, cams in cabinets.items():
            if not isinstance(cabinet, str) or not isinstance(cams, dict):
                continue
            for name, rtsp_host in cams.items():
                if not isinstance(name, str) or not isinstance(rtsp_host, str):
                    continue
                key = f"{address}::{cabinet}::{name}"
                iid = ids.get(key)
                if not isinstance(iid, str) or re.fullmatch(r"[0-9a-f]{32}", iid) is None:
                    iid = uuid5(NAMESPACE_URL, "dno-tool/camera/" + key).hex
                row = {"iid": iid, "address": address, "cabinet": cabinet, "name": name, "rtsp_host": rtsp_host}
                credential = links.get(iid)
                if isinstance(credential, str) and credential:
                    row["credential_iid"] = credential
                rows.append(row)
    return rows


def take_nodes(settings: dict[str, Any]) -> list[Any] | None:
    """Убрать из раздела nodes записи нод; вернуть их в формате nodes.json (нет - None)."""
    section = settings.get("nodes")
    if not isinstance(section, dict) or "nodes" not in section:
        return None
    records = section.pop("nodes")
    return [item for item in records if isinstance(item, dict)] if isinstance(records, list) else []


def take_web_users(settings: dict[str, Any]) -> list[Any] | None:
    """Убрать из раздела web пользователей; вернуть их в формате web_users.json (нет - None).

    Пароль уже хэш (convert_settings); не хэш входа не даёт."""
    section = settings.get("web")
    if not isinstance(section, dict) or "users" not in section:
        return None
    users = section.pop("users")
    return [{"username": user.get("username"), "password_hash": user.get("password")}
            for user in users if isinstance(user, dict)] if isinstance(users, list) else []


def take_lists(settings: dict[str, Any]) -> dict[str, Any] | None:
    """Убрать из раздела network списки пингера, порты сканера и подписи карты; вернуть их в
    формате lists.json (только найденные; ничего нет - None)."""
    network = settings.get("network")
    if not isinstance(network, dict):
        return None
    out: dict[str, Any] = {}
    hosts = network.pop("pinger_hosts", None)
    checked = network.pop("pinger_checked", None)
    colors = network.pop("pinger_colors", None)
    if isinstance(hosts, list):
        marked = {str(h).strip() for h in checked if str(h or "").strip()} if isinstance(checked, list) else set()
        colors = {str(k or "").strip(): v for k, v in colors.items()} if isinstance(colors, dict) else {}
        names = [str(h).strip() for h in hosts if str(h or "").strip()]
        out["pinger_hosts"] = [{"host": host, "checked": host in marked, "color": colors.get(host, "")}
                               for host in names]
    ports = network.pop("ports", None)
    if isinstance(ports, dict):
        rows = []
        for key, enabled in ports.items():
            try:
                port = int(key)
            except (TypeError, ValueError):
                continue
            rows.append({"port": port, "enabled": enabled})
        out["scanner_ports"] = rows
    names = network.pop("topology_node_names", None)
    if isinstance(names, dict):
        out["topology_names"] = [{"address": address, "name": label} for address, label in names.items()]
    return out or None


def take_records(settings: dict[str, Any], data: SourceData) -> None:
    """Убрать из параметров settings.json записи, которые хранятся таблицами (панели, камеры,
    ноды, пользователи веба, списки окон), и положить их в data."""
    data.toolbar = take_toolbar(settings)
    data.cameras = take_cameras(settings)
    data.nodes = take_nodes(settings)
    data.web_users = take_web_users(settings)
    data.lists = take_lists(settings)


def read_files(source: Path) -> SourceData:
    """Каталог с JSON-файлами dno-tool."""
    data = SourceData(KIND_FILES, str(source))
    files = {
        "settings": paths.legacy_settings_file(source),
        "hosts": paths.legacy_hosts_file(source),
        "commands": paths.legacy_commands_file(source),
    }
    for name, path in files.items():
        if not path.is_file():
            continue
        data.files[name] = str(path)
        try:
            value = _read_json(path)
        except (OSError, ValueError) as exc:
            data.errors[name] = f"{path.name}: {exc}"
            continue
        if name == "settings":
            if not isinstance(value, dict):
                data.errors[name] = "settings.json: ожидается объект"
                continue
            data.credentials, warnings = convert_credentials(value)
            data.warnings.extend(warnings)
            value, warnings = convert_settings(value)
            data.warnings.extend(warnings)
            take_records(value, data)
        elif name in ("hosts", "commands") and not isinstance(value, list):
            data.errors[name] = f"{path.name}: ожидается список"
            continue
        elif name == "hosts":
            rename_host_fields(value)
        setattr(data, name, value)
    return data


def _read_source_settings(db_path: Path, warnings: list[str]) -> dict[str, Any]:
    """Параметры базы другой копии: config.conf рядом с ней; база прежнего формата - таблица settings."""
    from core.storage.configfile import FILE_NAME, ConfigFile

    config = db_path.parent / FILE_NAME
    if config.is_file():
        try:
            return ConfigFile(config).read()
        except StorageError as exc:
            warnings.append(f"Параметры не прочитаны: {exc.message}")
            return {}
    import sqlite3

    settings: dict[str, Any] = {}
    try:
        conn = sqlite3.connect(f"file:{db_path.as_posix()}?mode=ro", uri=True)
        try:
            rows = conn.execute("SELECT section, value FROM settings ORDER BY rowid").fetchall()
        finally:
            conn.close()
    except sqlite3.Error:
        return settings
    for name, raw in rows:
        try:
            settings[name] = json.loads(raw)
        except ValueError:
            warnings.append(f"Раздел настроек «{name}» повреждён и пропущен")
    return settings


def read_database(path: Path) -> SourceData:
    """База другой копии программы (схема этой версии); секреты раскрываются её ключом."""
    db_path = path if path.is_file() else paths.database_file(path)
    base = db_path.parent
    data = SourceData(KIND_DATABASE, str(db_path))
    if not db_path.is_file():
        data.errors["database"] = f"Нет базы {db_path}"
        return data
    import sqlite3

    try:
        conn = sqlite3.connect(f"file:{db_path.as_posix()}?mode=ro", uri=True)
    except sqlite3.Error as exc:
        data.errors["database"] = f"База не открывается: {exc}"
        return data
    try:
        from core.cameras import tables as camera_tables
        from core.commands import task_tables
        from core.nodes import tables as node_tables
        from core.storage import key_store, lists, toolbar
        from core.storage.host_tables import read_tree, serialize
        from core.web import tables as web_tables

        credential_rows = conn.execute(
            "SELECT scope, iid, name, login, secret FROM credentials ORDER BY scope, position, rowid").fetchall()
        defaults = dict(conn.execute("SELECT scope, credential_iid FROM credential_defaults").fetchall())
        nodes = read_tree(conn)
        data.commands = task_tables.read_file_data(conn)
        data.toolbar = toolbar.read_file_data(conn)
        data.cameras = camera_tables.read_file_data(conn)
        nodes_rows = node_tables.read_rows(conn)
        data.web_users = web_tables.read_rows(conn)
        data.lists = lists.read_file_data(conn)
        key_rows = key_store.read_rows(conn)
    except sqlite3.Error as exc:
        data.errors["database"] = f"База не читается: {exc}"
        return data
    finally:
        conn.close()
    if nodes:
        data.hosts = serialize(nodes)
    settings = _read_source_settings(db_path, data.warnings)
    credentials: dict[str, Any] = {}
    for scope, iid, name, login, secret in credential_rows:
        section = credentials.setdefault(scope, {"default_iid": defaults.get(scope, ""), "items": []})
        section["items"].append({"iid": iid, "name": name, "login": login, "secret": secret})
    if settings or credentials or nodes_rows or key_rows:
        source_box = None
        key_file = paths.secret_key_file(base)
        try:
            if key_file.is_file():
                source_box = secrets.load_box(key_file)
        except (OSError, secrets.SecretError) as exc:
            data.warnings.append(f"Ключ секретов источника не читается: {exc}")
        if source_box is None:
            from core.storage.secret_fields import strip_settings

            data.warnings.append("Ключа секретов источника нет: пароли и ключи SSH ядра не перенесены")
            settings = strip_settings(settings)
            credentials = rewrap_credentials(credentials, None, None)
            data.nodes = rewrap_rows(nodes_rows, "secret", NODE_RECORD_SECRET, None, None)
        else:
            target = secrets.store_box()
            settings = rewrap_settings(settings, source_box, target, data.warnings)
            credentials = rewrap_credentials(credentials, source_box, target, data.warnings)
            data.nodes = rewrap_rows(nodes_rows, "secret", NODE_RECORD_SECRET, source_box, target, data.warnings)
            data.ssh_keys = rewrap_rows(key_rows, "private_key", CORE_SSH_KEY, source_box, target, data.warnings)
        if settings:
            data.settings = settings
        if credentials:
            data.credentials = credentials
    return data


def read_source(source: Path, box: secrets.SecretBox | None = None) -> SourceData:
    """Источник по пути: база программы или каталог файлов.

    `box` - ящик секретов принимающей базы: перенесённые секреты защищаются им, а не ящиком,
    который окажется общим у процесса.
    """
    if box is not None:
        with secrets.bind_box(box):
            return read_source(source)
    source = Path(source).expanduser()
    if source.is_file() and source.suffix.lower() == ".db":
        return read_database(source)
    if not source.is_dir():
        raise Invalid(f"Источник не найден: {source}")
    legacy = (paths.legacy_settings_file(source), paths.legacy_hosts_file(source), paths.legacy_commands_file(source))
    # Каталог данных программы (~/.dno-tool) - он же каталог dno-tool: любой файл dno-tool в нём важнее базы.
    if paths.database_file(source).is_file() and not any(path.is_file() for path in legacy):
        return read_database(source)
    return read_files(source)


def summary(data: SourceData) -> dict[str, Any]:
    """Что найдено в источнике: по видам - есть ли, краткая сводка, ошибка."""
    from core.commands.store import count_tasks

    def hosts_count(nodes: Any) -> int:
        total = 0
        for node in nodes if isinstance(nodes, list) else []:
            if isinstance(node, dict):
                if "name" in node and "host" in node:
                    total += 1
                else:
                    total += sum(hosts_count(value) for value in node.values() if isinstance(value, list))
        return total

    items: dict[str, Any] = {}
    for name in ITEMS:
        value = data.item(name)
        text = ""
        if name == "settings" and value is not None:
            count = sum(len(section.get("items") or []) for section in (data.credentials or {}).values()
                        if isinstance(section, dict))
            text = f"разделов: {len(value)}" + (f", учётных данных: {count}" if count else "")
            if data.cameras:
                text += f", камер: {len(data.cameras)}"
        elif name == "hosts" and value is not None:
            text = f"хостов: {hosts_count(value)}"
        elif name == "commands" and (value is not None or data.toolbar is not None):
            try:
                text = f"задач: {count_tasks(value)}" if value is not None else ""
            except Exception:  # noqa: BLE001
                text = ""
            if data.toolbar:
                text = ", ".join(filter(None, [text, f"панелей: {len(data.toolbar)}"]))
            items[name] = {"found": True, "summary": text, "error": data.errors.get(name, ""),
                           "file": data.files.get(name, "")}
            continue
        items[name] = {"found": value is not None, "summary": text, "error": data.errors.get(name, ""),
                       "file": data.files.get(name, "")}
    return {"kind": data.kind, "source": data.source, "items": items, "warnings": list(data.warnings),
            "error": data.errors.get("database", "")}


def _valid_hosts(nodes: Any, skipped: list[str]) -> list[Any]:
    """Дерево без хостов, не прошедших проверку (их имена - в skipped): один неверный хост
    не должен срывать перенос всего списка. Неизвестные поля здесь не мешают: их
    отбрасывает импорт с предупреждением."""
    from protocol.hosts import HOST_FIELD_ORDER, validate_host

    out: list[Any] = []
    for node in nodes if isinstance(nodes, list) else [nodes]:
        if not isinstance(node, dict):
            continue
        if "name" in node and "host" in node:
            # Сервер VNC хоста dno-tool не переносится: его определяет сам хост.
            node = {key: value for key, value in node.items() if key != "vnc_server"}
            error = validate_host({key: value for key, value in node.items() if key in HOST_FIELD_ORDER})
            if error:
                skipped.append(f"Хост «{node.get('name')}» ({node.get('host')}) пропущен: {error}")
            else:
                out.append(node)
            continue
        folder = {key: _valid_hosts(value, skipped) for key, value in node.items() if isinstance(value, list)}
        if folder:
            out.append(folder)
    return out


def apply(db: Database, data: SourceData, modes: dict[str, str], *, resolution: dict[str, str] | None = None
          ) -> list[str]:
    """Перенести выбранные виды данных в базу одной транзакцией; вернуть отчёт."""
    from core.commands.store import CommandStore, count_tasks
    from core.commands.task_tables import has_tasks
    from core.storage import host_tables
    from core.storage.hosts import HostStore

    for name, mode in modes.items():
        if name not in ITEMS:
            raise Invalid(f"Неизвестный вид данных: {name}")
        if mode not in MODES:
            raise Invalid(f"Неизвестный режим: {mode}")
    report: list[str] = []
    with db.transaction():
        settings_mode = modes.get("settings", "skip")
        if settings_mode != "skip" and data.settings is not None:
            current = db.read_settings()
            if settings_mode == "replace":
                write = dict(data.settings)
                deleted = [key for key in current if key not in write]
            elif settings_mode == "missing" and current:
                write, deleted = {}, []
                report.append("Настройки: уже есть, не изменены")
            else:
                write = {key: value for key, value in data.settings.items() if key not in current}
                deleted = []
            if write or deleted:
                db.write_settings(write, deleted)
                report.append(f"Настройки: перенесено разделов {len(write)}")
            elif settings_mode != "missing":
                report.append("Настройки: нечего переносить")
        if settings_mode != "skip" and data.credentials:
            report.extend(_apply_credentials(db, data.credentials, settings_mode))
        if settings_mode != "skip" and data.cameras is not None:
            report.extend(_apply_cameras(db, data.cameras, settings_mode))
        if settings_mode != "skip":
            report.extend(_apply_records(db, data, settings_mode))

        hosts_mode = modes.get("hosts", "skip")
        if hosts_mode != "skip" and data.hosts is not None:
            skipped: list[str] = []
            data.hosts = _valid_hosts(data.hosts, skipped)
            report.extend(skipped)
            store = HostStore(db)
            store.load()
            has_hosts = host_tables.has_hosts(db)
            if hosts_mode == "missing" and has_hosts:
                report.append("Хосты: уже есть, не изменены")
            elif hosts_mode == "merge":
                _revision, added = store.merge_new_hosts(data.hosts, report)
                report.append(f"Хосты: добавлено {added}")
            else:
                _revision, count = store.import_file_data(data.hosts, None, report)
                report.append(f"Хосты: перенесено {count}")

        commands_mode = modes.get("commands", "skip")
        if commands_mode != "skip" and data.commands is not None:
            commands = CommandStore(db)
            commands.load()
            has_commands = has_tasks(db)
            if commands_mode == "missing" and has_commands:
                report.append("Задачи: уже есть, не изменены")
            else:
                if commands_mode == "merge":
                    result = commands.import_merge(data.commands, resolution)
                else:
                    result = commands.import_replace(data.commands)
                report.extend(result.get("warnings") or [])
                commands.save()
                report.append(f"Задачи: перенесено {count_tasks(commands.snapshot()['tasks'])}")
        if commands_mode != "skip" and data.toolbar is not None:
            report.extend(_apply_toolbar(db, data.toolbar, commands_mode))
        db.set_meta("migrated_from", data.source)
    report.extend(data.warnings)
    return report


def _apply_toolbar(db: Database, raw: list[Any], mode: str) -> list[str]:
    """Панели источника по режиму задач; кнопки на отсутствующие задачи отбрасываются."""
    from core.commands.task_tables import task_iids
    from core.storage.toolbar import clean_panels, drop_orphan_buttons, read_panels, write_panels

    current = read_panels(db)
    if mode == "missing" and current:
        return ["Панели: уже есть, не изменены"]
    report: list[str] = []
    panels = clean_panels(raw)
    if mode == "merge":
        known = {panel["iid"] for panel in current}
        known_buttons = {button["iid"] for panel in current for button in panel["buttons"]}
        added = [panel for panel in panels if panel["iid"] not in known]
        for panel in added:
            for button in panel["buttons"]:
                if button["iid"] in known_buttons:
                    button["iid"] = uuid.uuid4().hex
        panels = current + added
        message = f"Панели: добавлено {len(added)}"
    else:
        message = f"Панели: перенесено {len(panels)}"
    with db.transaction() as conn:
        drop_orphan_buttons(panels, task_iids(conn), report)
        write_panels(conn, panels)
    return [message, *report]


def _apply_cameras(db: Database, raw: list[Any], mode: str) -> list[str]:
    """Камеры источника по режиму настроек (после учётных данных: камеры ссылаются на них)."""
    from core.cameras import tables

    report: list[str] = []
    with db.transaction() as conn:
        current = tables.read_rows(conn)
        if mode == "missing" and current:
            return ["Камеры: уже есть, не изменены"]
        rows = tables.clean_rows(raw, tables.known_credentials(conn), report)
        if mode == "merge":
            iids = {row["iid"] for row in current}
            keys = {(row["address"], row["cabinet"], row["name"]) for row in current}
            added = [row for row in rows
                     if row["iid"] not in iids and (row["address"], row["cabinet"], row["name"]) not in keys]
            tables.write_rows(conn, current + added)
            message = f"Камеры: добавлено {len(added)}"
        else:
            tables.write_rows(conn, rows)
            message = f"Камеры: перенесено {len(rows)}"
    return [message, *report]


def _apply_table(db: Database, label: str, raw: Any, mode: str, read: Any, clean: Any, write: Any,
                 key: str) -> list[str]:
    """Записи одной таблицы источника по режиму настроек: replace - заменить, merge - добавить
    записи с новыми ключами, missing - только в пустую таблицу."""
    report: list[str] = []
    with db.transaction() as conn:
        current = read(conn)
        if mode == "missing" and current:
            return [f"{label}: уже есть, не изменены"] if raw else []
        rows = clean(raw, report)
        if mode == "merge":
            known = {row[key] for row in current}
            added = [row for row in rows if row[key] not in known]
            write(conn, clean(current + added, None))
            message = f"{label}: добавлено {len(added)}" if added else ""
        else:
            write(conn, rows)
            message = f"{label}: перенесено {len(rows)}" if rows or current else ""
    return [line for line in (message, *report) if line]


def _apply_records(db: Database, data: SourceData, mode: str) -> list[str]:
    """Ноды, пользователи веба, списки окон и ключи SSH ядра источника (None - не меняются)."""
    from core.nodes import tables as node_tables
    from core.storage import key_store, lists
    from core.web import tables as web_tables

    report: list[str] = []
    if data.nodes is not None:
        report += _apply_table(db, "Ноды", data.nodes, mode, node_tables.read_rows, node_tables.clean_rows,
                               node_tables.write_rows, "iid")
    if data.web_users is not None:
        report += _apply_table(db, "Пользователи веба", data.web_users, mode, web_tables.read_rows,
                               web_tables.clean_rows, web_tables.write_rows, "username")
    labels = {"pinger_hosts": "Список пингера", "scanner_ports": "Порты сканера", "topology_names": "Подписи карты сети"}
    for name, raw in (data.lists or {}).items():
        if name not in lists.LISTS:
            continue

        def clean(value: Any, out: list[str] | None, name: str = name) -> list[dict[str, Any]]:
            rows, skipped = lists.clean_list(name, value)
            if skipped and out is not None:
                out.append(f"{labels[name]}: пропущено неверных или повторяющихся записей {skipped}")
            return rows

        report += _apply_table(db, labels[name], raw, mode, lambda conn, name=name: lists.read_list(conn, name), clean,
                               lambda conn, rows, name=name: lists.write_list(conn, name, rows), lists.KEYS[name])
    if data.ssh_keys is not None:
        report += _apply_table(db, "Ключи SSH ядра", data.ssh_keys, mode, key_store.read_rows, key_store.clean_rows,
                               key_store.write_rows, "name")
    return report


def _apply_credentials(db: Database, credentials: dict[str, Any], mode: str) -> list[str]:
    """Учётные данные источника по режиму настроек; удалённые записи очищают ссылки хостов и камер."""
    from core.storage.credentials import SCOPES, CredentialStore

    store = CredentialStore(db)
    report: list[str] = []
    for scope, section in credentials.items():
        if scope not in SCOPES or not isinstance(section, dict):
            continue
        items = [item for item in section.get("items") or [] if isinstance(item, dict)]
        current = store.export(scope)
        if mode == "missing" and current["items"]:
            report.append("Учётные данные: уже есть, не изменены")
            continue
        if mode == "merge":
            known = {item["iid"] for item in current["items"]}
            added = [item for item in items if item.get("iid") not in known]
            default = current["default_iid"] or str(section.get("default_iid") or "")
            store.import_raw(scope, {"default_iid": default, "items": current["items"] + added})
            report.append(f"Учётные данные: добавлено {len(added)}")
        else:
            store.import_raw(scope, {"default_iid": section.get("default_iid") or "", "items": items})
            report.append(f"Учётные данные: перенесено {len(items)}")
    return report


def import_from(source: Path, base: Path) -> list[str]:
    """Перенос без запуска ядра (`python -m core --import-from`): только отсутствующее."""
    secrets.configure(paths.secret_key_file(base), dpapi_scope="user")
    db = Database(paths.database_file(base))
    try:
        if db.error:
            raise StorageError(db.error)
        data = read_source(source)
        if data.errors.get("database"):
            raise Invalid(data.errors["database"])
        report = apply(db, data, {name: "missing" for name in ITEMS})
        report.extend(f"{name}: {error}" for name, error in data.errors.items())
        return report
    finally:
        db.close()
