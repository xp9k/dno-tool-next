"""Экспорт, импорт и копирование данных хранилища.

Архив `.dnodata` - zip (формат FORMAT, другие форматы не читаются):
- `manifest.json`: версия формата, версия программы, время, состав, есть ли секреты, соль;
- `settings.json` - параметры разделов (раздел -> объект); раздел `tls` - действующий ключ TLS ядра
  (core/tls_key.py), в том числе встроенный: у другой сборки он может быть своим. Он есть только в архиве с
  паролем от владельца машинных параметров, без него импорт ключ не меняет;
- `credentials.json` - учётные данные {scope: {default_iid, items: [{iid, name, login, secret}]}},
  `cameras.json` - камеры (список {iid, address, cabinet, name, rtsp_host, credential_iid?},
  core/cameras/tables.py), `nodes.json` - записи нод (core/nodes/tables.py), `web_users.json` -
  пользователи веба (core/web/tables.py), `lists.json` - списки пингера, сканера и карты
  (core/storage/lists.py), `ssh_keys.json` - ключи SSH ядра (core/storage/key_store.py, только
  в архиве с паролем); все входят в раздел архива «settings»;
- `hosts.json` - дерево хостов (хост - словарь с `name`, `host` и полями схемы, в том числе
  `credential_iid`; папка - `{"Имя": [...]}`);
- `commands.json` - дерево задач (формат commands.json), `toolbar.json` - пользовательские панели
  (список панелей с кнопками, core/storage/toolbar.py); оба входят в раздел архива «commands»;
- `tools/<имя>.json` - данные инструмента: пары ключ-значение (`kv`), данные по хостам
  (`hosts`: iid -> ключ -> значение) и свои таблицы (`version`, `schema`, `rows`).

При записи данные хостов, которых в базе нет, пропускаются (в отчёт), SQL схемы
инструмента из архива выполняется с тем же запретом чужих таблиц, что и у самого
инструмента, и только операторы CREATE TABLE / CREATE INDEX.

Секреты: без пароля экспорта они вырезаются (хэши паролей веба тоже, ключей SSH ядра в
таком архиве нет); с паролем перешифровываются ключом из пароля (core.secrets.export_box) и
при импорте - ключом целевого хранилища. Копирование между хранилищами (переключение
места хранения) перешифровывает их сразу ключом цели.
"""

from __future__ import annotations

import base64
import io
import json
import logging
import time
import zipfile
from dataclasses import dataclass, field
from pathlib import Path
from typing import TYPE_CHECKING, Any

import re

from core import secrets
from core.errors import Conflict, CoreError, Invalid, StorageError
from core.cameras import tables as camera_tables
from core.commands import task_tables
from core.nodes import tables as node_tables
from core.storage import host_tables, key_store, lists, toolbar
from core.storage.db import Database, _split_sql
from core.storage.secret_fields import (
    CORE_SSH_KEY,
    NODE_RECORD_SECRET,
    TLS_PRIVATE_KEY,
    TLS_SECTION,
    host_data_purpose,
    replaced_sections,
    rewrap_credentials,
    rewrap_rows,
    rewrap_settings,
    rewrap_tool_value,
    strip_rows,
    strip_settings,
    tls_key_stored,
    tool_purpose,
)
from core.web import tables as web_tables
from core.agents import tables as agent_tables
from protocol import paths

if TYPE_CHECKING:
    from core.tls_key import TlsKey

log = logging.getLogger(__name__)

FORMAT = 1
ARCHIVE_SUFFIX = ".dnodata"
SECTIONS = ("settings", "hosts", "commands", "tools")
_MAX_ARCHIVE = 256 * 1024 * 1024


@dataclass
class Snapshot:
    settings: dict[str, Any] = field(default_factory=dict)
    # scope -> {"default_iid", "items": [{iid, name, login, secret}]}
    credentials: dict[str, Any] = field(default_factory=dict)
    hosts: list[Any] | None = None
    commands: list[Any] | None = None
    # Пользовательские панели (формат toolbar.json); None - панелей нет.
    toolbar: list[Any] | None = None
    # Камеры (формат cameras.json); None - камер нет.
    cameras: list[Any] | None = None
    # Записи нод (nodes.json) и пользователи веба (web_users.json); None - нет.
    nodes: list[Any] | None = None
    web_users: list[Any] | None = None
    # Списки окон (lists.json); None - нет.
    lists: dict[str, Any] | None = None
    # Ключи SSH ядра (ssh_keys.json); None - не переносятся (архив без пароля).
    ssh_keys: list[Any] | None = None
    # Агенты хостов (только перенос между местами хранения: агенты продолжают отчитываться); None - нет.
    agents: list[Any] | None = None
    # Расписания заданий агентов (ссылаются на хосты и задачи; только перенос между местами хранения).
    agent_schedules: list[Any] | None = None
    # имя -> {"kv": {...}, "hosts": {iid: {...}}, "version": n, "schema": [sql], "rows": {таблица: [[...]]}}
    tools: dict[str, dict[str, Any]] = field(default_factory=dict)


def _encode_cell(value: Any) -> Any:
    if isinstance(value, bytes):
        return {"$b64": base64.b64encode(value).decode("ascii")}
    return value


def _decode_cell(value: Any) -> Any:
    if isinstance(value, dict) and set(value) == {"$b64"}:
        return base64.b64decode(value["$b64"])
    return value


def take_snapshot(db: Database) -> Snapshot:
    """Все данные базы в памяти (секреты как хранятся)."""
    from core.storage.credentials import SCOPES, CredentialStore

    snap = Snapshot(settings=db.read_settings())
    credentials = CredentialStore(db)
    for scope in SCOPES:
        section = credentials.export(scope)
        if section["items"]:
            snap.credentials[scope] = section
    snap.hosts = host_tables.read_file_data(db)
    snap.commands = task_tables.read_file_data(db)
    snap.toolbar = toolbar.read_file_data(db)
    snap.cameras = camera_tables.read_file_data(db)
    snap.nodes = node_tables.read_file_data(db)
    snap.web_users = web_tables.read_file_data(db)
    snap.lists = lists.read_file_data(db)
    snap.ssh_keys = key_store.read_file_data(db)
    snap.agents = agent_tables.read_file_data(db)
    snap.agent_schedules = agent_tables.read_schedules(db)
    for namespace, key, value in db.query("SELECT namespace, key, value FROM kv ORDER BY namespace, key"):
        try:
            snap.tools.setdefault(namespace, {"kv": {}})["kv"][key] = json.loads(value)
        except ValueError:
            log.error("Данные «%s/%s» повреждены и не перенесены", namespace, key)
    for namespace, iid, key, value in db.query("SELECT namespace, iid, key, value FROM host_data ORDER BY namespace, iid, key"):
        # Одноразовая связь с загруженным Recovery остаётся у исходного ядра.
        if namespace == "recovery" and key == "resume":
            continue
        try:
            entry = snap.tools.setdefault(namespace, {"kv": {}})
            entry.setdefault("hosts", {}).setdefault(iid, {})[key] = json.loads(value)
        except ValueError:
            log.error("Данные «%s/%s/%s» повреждены и не перенесены", namespace, iid, key)
    for (owner, version) in db.query("SELECT owner, version FROM schema WHERE substr(owner, 1, 5)='tool:'"):
        namespace = owner[5:]
        prefix = f"t_{namespace}_"
        entry = snap.tools.setdefault(namespace, {"kv": {}})
        entry["version"] = version
        entry["schema"] = [sql for (sql,) in db.query(
            "SELECT sql FROM sqlite_master WHERE sql IS NOT NULL AND substr(name, 1, ?)=? "
            "ORDER BY CASE type WHEN 'table' THEN 0 ELSE 1 END, rowid", (len(prefix), prefix))]
        entry["rows"] = {}
        for (table,) in db.query("SELECT name FROM sqlite_master WHERE type='table' AND substr(name, 1, ?)=?",
                                 (len(prefix), prefix)):
            entry["rows"][table] = [[_encode_cell(cell) for cell in row]
                                    for row in db.query(f'SELECT * FROM "{table}"')]
    return snap


def rewrap_snapshot(snap: Snapshot, source: secrets.SecretBox | None, target: secrets.SecretBox | None,
                    report: list[str]) -> Snapshot:
    """Копия снимка с секретами под ключом target (None - секреты вырезаются)."""
    out = Snapshot(hosts=snap.hosts, commands=snap.commands, toolbar=snap.toolbar, cameras=snap.cameras,
                   lists=snap.lists, agents=snap.agents, agent_schedules=snap.agent_schedules)
    if source is None or target is None:
        out.settings = strip_settings(snap.settings)
        out.web_users = strip_rows(snap.web_users, "password_hash")
        out.ssh_keys = None
    else:
        out.settings = rewrap_settings(snap.settings, source, target, report)
        out.web_users = snap.web_users
        out.ssh_keys = rewrap_rows(snap.ssh_keys, "private_key", CORE_SSH_KEY, source, target, report)
    out.credentials = rewrap_credentials(snap.credentials, source, target, report)
    out.nodes = rewrap_rows(snap.nodes, "secret", NODE_RECORD_SECRET, source, target, report)
    for namespace, entry in snap.tools.items():
        copy = dict(entry)
        kv = {}
        for key, value in entry.get("kv", {}).items():
            try:
                kv[key] = rewrap_tool_value(value, tool_purpose(namespace, key), source, target)
            except secrets.SecretError as exc:
                report.append(exc.message)
                kv[key] = rewrap_tool_value(value, "", None, None)
        copy["kv"] = kv
        hosts: dict[str, dict[str, Any]] = {}
        for iid, values in (entry.get("hosts") or {}).items():
            if not isinstance(values, dict):
                continue
            hosts[iid] = {}
            for key, value in values.items():
                try:
                    hosts[iid][key] = rewrap_tool_value(value, host_data_purpose(namespace, iid, key), source, target)
                except secrets.SecretError as exc:
                    report.append(exc.message)
                    hosts[iid][key] = rewrap_tool_value(value, "", None, None)
        if hosts:
            copy["hosts"] = hosts
        out.tools[namespace] = copy
    return out


_SCHEMA_STATEMENT = re.compile(r"^\s*CREATE\s+(TABLE|(UNIQUE\s+)?INDEX)\s", re.IGNORECASE)


def write_snapshot(db: Database, snap: Snapshot, sections: set[str] | None = None) -> list[str]:
    """Заменить данные базы содержимым снимка (выбранные разделы) одной транзакцией."""
    sections = set(SECTIONS) if sections is None else sections
    report: list[str] = []
    with db.transaction() as conn:
        if "settings" in sections:
            from core.storage.credentials import SCOPES, CredentialStore

            current = db.read_settings()
            settings, deleted = replaced_sections(current, snap.settings)
            db.write_settings(settings, deleted)
            if tls_key_stored(current) and not tls_key_stored(settings):
                report.append("Ключ TLS ядра: в исходных данных своего ключа нет, оставлен ключ этого хранилища")
            report.append(f"Настройки: разделов {len(snap.settings)}")
            # Учётные данные - раньше хостов: хосты ссылаются на них.
            credentials = CredentialStore(db)
            for scope in SCOPES:
                credentials.import_raw(scope, snap.credentials.get(scope))
            camera_tables.write_file_data(db, snap.cameras, report)
            write_records(conn, snap, report)
        # Хосты - раньше данных инструментов: те ссылаются на них.
        if "hosts" in sections:
            host_tables.write_file_data(db, snap.hosts, report)
            if snap.agents is not None:
                agent_tables.write_file_data(conn, snap.agents, report)
        if "commands" in sections:
            # Задачи - раньше панелей: кнопки ссылаются на них.
            task_tables.write_file_data(db, snap.commands, report)
            toolbar.write_file_data(db, snap.toolbar, report)
        # Расписания агентов - после хостов и задач: ссылаются на те и другие.
        if "hosts" in sections and "commands" in sections and snap.agent_schedules is not None:
            agent_tables.write_schedules(conn, snap.agent_schedules, report)
        if "hosts" in sections and snap.hosts is not None:
            report.append("Хосты перенесены")
        if "commands" in sections and snap.commands is not None:
            report.append("Задачи перенесены")
        if "tools" in sections:
            written = 0
            for namespace, entry in snap.tools.items():
                try:
                    _write_tool(db, conn, namespace, entry, report)
                    written += 1
                except (Invalid, StorageError) as exc:
                    report.append(f"Данные инструмента «{namespace}» не перенесены: {exc.message}")
            if written:
                report.append(f"Данные инструментов: {written}")
    return report


def write_records(conn: Any, snap: Snapshot, report: list[str]) -> None:
    """Записи нод, пользователи веба, списки окон и ключи SSH ядра снимка (замена) внутри
    открытой транзакции; ключей нет в снимке (None) - ключи базы не меняются."""
    node_tables.write_rows(conn, node_tables.clean_rows(snap.nodes, report))
    web_tables.write_rows(conn, web_tables.clean_rows(snap.web_users, report))
    lists.write_file_data(conn, {name: [] for name in lists.LISTS} | (snap.lists or {}), report)
    if snap.ssh_keys is not None:
        key_store.write_rows(conn, key_store.clean_rows(snap.ssh_keys, report))


def _write_tool(db: Database, conn: Any, namespace: str, entry: dict[str, Any], report: list[str]) -> None:
    """Данные одного инструмента в точке сохранения: ошибка откатывает только их."""
    from core.storage.tooldata import ToolStorage, check_namespace

    check_namespace(namespace)
    if not isinstance(entry, dict):
        raise Invalid("ожидается объект")
    tool = ToolStorage(db, namespace, lambda change: None)
    known_hosts = {row[0] for row in conn.execute("SELECT iid FROM hosts")}
    with db.transaction():
        # Внешние ключи - в конце транзакции: строки удалённых хостов убираются до неё.
        conn.execute("PRAGMA defer_foreign_keys=ON")
        conn.execute("DELETE FROM kv WHERE namespace=?", (namespace,))
        now = time.time()
        conn.executemany(
            "INSERT INTO kv(namespace, key, value, updated_at) VALUES(?, ?, ?, ?)",
            [(namespace, key, json.dumps(value, ensure_ascii=False), now)
             for key, value in (entry.get("kv") or {}).items()],
        )
        conn.execute("DELETE FROM host_data WHERE namespace=?", (namespace,))
        skipped = 0
        rows = []
        for iid, values in (entry.get("hosts") or {}).items():
            if not isinstance(values, dict):
                continue
            if iid not in known_hosts:
                skipped += len(values)
                continue
            rows.extend((namespace, iid, key, json.dumps(value, ensure_ascii=False), now)
                        for key, value in values.items() if not (namespace == "recovery" and key == "resume"))
        conn.executemany("INSERT INTO host_data(namespace, iid, key, value, updated_at) VALUES(?, ?, ?, ?, ?)", rows)
        if entry.get("schema"):
            prefix = f"t_{namespace}_"
            for (table,) in conn.execute(
                "SELECT name FROM sqlite_master WHERE type='table' AND substr(name, 1, ?)=?", (len(prefix), prefix),
            ).fetchall():
                conn.execute(f'DROP TABLE "{table}"')
            for sql in entry["schema"]:
                statements = _split_sql(str(sql))
                if len(statements) != 1 or not _SCHEMA_STATEMENT.match(statements[0]):
                    raise Invalid("схема таблиц: допустимы только CREATE TABLE и CREATE INDEX")
                tool.run_schema_sql(conn, statements[0])
            for table, table_rows in (entry.get("rows") or {}).items():
                if not table.startswith(prefix) or not table_rows:
                    continue
                if table not in tool.tables():
                    raise Invalid(f"нет таблицы {table} в схеме")
                marks = ",".join("?" * len(table_rows[0]))
                conn.executemany(f'INSERT INTO "{table}" VALUES ({marks})',
                                 [[_decode_cell(cell) for cell in row] for row in table_rows])
            for table in tool.tables():
                for (column,) in conn.execute(
                    "SELECT \"from\" FROM pragma_foreign_key_list(?) WHERE \"table\"='hosts'", (table,)).fetchall():
                    skipped += conn.execute(
                        f'DELETE FROM "{table}" WHERE "{column}" NOT IN (SELECT iid FROM hosts)').rowcount
            conn.execute(
                "INSERT INTO schema(owner, version) VALUES(?, ?) "
                "ON CONFLICT(owner) DO UPDATE SET version=excluded.version",
                (f"tool:{namespace}", int(entry.get("version") or 0)),
            )
        if skipped:
            report.append(f"Данные инструмента «{namespace}»: пропущено записей хостов, которых нет: {skipped}")


def has_user_data(db: Database) -> bool:
    return host_tables.has_hosts(db) or task_tables.has_tasks(db)


def copy_storage(source_db: Database, target_base: Path, *, replace: bool, tls_key: bool = True) -> list[str]:
    """Скопировать все данные в другое хранилище (секреты - ключом цели). tls_key=False - раздел ключа TLS ядра
    источника не действует (данные пользователя службы) и не переносится."""
    from core.storage.location import protect_system_dir

    target_db = Database(paths.database_file(target_base))
    try:
        if target_db.error:
            raise Invalid(target_db.error)
        if has_user_data(target_db) and not replace:
            raise Conflict("В выбранном хранилище уже есть данные: заменить их?", 0)
        target_box = secrets.load_box(paths.secret_key_file(target_base))
        report: list[str] = []
        snap = rewrap_snapshot(take_snapshot(source_db), source_db.box, target_box, report)
        if not tls_key:
            snap.settings.pop(TLS_SECTION, None)
        report = write_snapshot(target_db, snap) + report
    finally:
        target_db.close()
    if target_base == paths.system_dir():
        protect_system_dir(target_base)
    return report


# --- Архив --------------------------------------------------------------------------

def export_archive(db: Database, *, sections: list[str] | None = None, password: str = "",
                   version: str = "", tls_key: str = "") -> bytes:
    """Архив .dnodata с выбранными разделами; секреты - только с паролем экспорта. tls_key - действующий ключ
    TLS ядра (TlsKey.export_raw): раздел `tls` базы сам по себе в архив не попадает."""
    chosen = [name for name in (sections or SECTIONS) if name in SECTIONS]
    if not chosen:
        raise Invalid("Не выбрано ни одного раздела")
    report: list[str] = []
    salt = secrets.new_salt()
    target = secrets.export_box(password, salt) if password else None
    source = take_snapshot(db)
    source.settings.pop(TLS_SECTION, None)
    snap = rewrap_snapshot(source, db.box if target else None, target, report)
    if target is not None and tls_key:
        snap.settings[TLS_SECTION] = {"private_key": secrets.protect(tls_key, TLS_PRIVATE_KEY, target)}
    manifest = {"format": FORMAT, "version": version, "created_at": time.time(), "sections": chosen,
                "secrets": bool(password), "salt": base64.b64encode(salt).decode("ascii") if password else "",
                "warnings": report}
    buffer = io.BytesIO()
    with zipfile.ZipFile(buffer, "w", compression=zipfile.ZIP_DEFLATED) as archive:
        def put(name: str, value: Any) -> None:
            archive.writestr(name, json.dumps(value, ensure_ascii=False, indent=4))

        put("manifest.json", manifest)
        if "settings" in chosen:
            put("settings.json", snap.settings)
            put("credentials.json", snap.credentials)
            if snap.cameras is not None:
                put("cameras.json", snap.cameras)
            put("nodes.json", snap.nodes or [])
            put("web_users.json", snap.web_users or [])
            put("lists.json", snap.lists or {})
            if snap.ssh_keys is not None:
                put("ssh_keys.json", snap.ssh_keys)
        for name, section in (("hosts", "hosts"), ("commands", "commands"), ("toolbar", "commands")):
            if section in chosen and getattr(snap, name) is not None:
                put(f"{name}.json", getattr(snap, name))
        if "tools" in chosen:
            for namespace, entry in snap.tools.items():
                put(f"tools/{namespace}.json", entry)
    return buffer.getvalue()


def read_archive(content: bytes, password: str = "",
                 box: secrets.SecretBox | None = None) -> tuple[dict[str, Any], Snapshot, list[str]]:
    """(манифест, снимок с секретами под ключом хранилища, предупреждения)."""
    if len(content) > _MAX_ARCHIVE:
        raise Invalid("Архив слишком большой")
    try:
        archive = zipfile.ZipFile(io.BytesIO(content))
    except zipfile.BadZipFile:
        raise Invalid("Файл не является архивом данных программы") from None
    with archive:
        names = set(archive.namelist())

        def get(name: str) -> Any:
            return json.loads(archive.read(name).decode("utf-8")) if name in names else None

        try:
            manifest = get("manifest.json")
        except ValueError:
            manifest = None
        if not isinstance(manifest, dict) or manifest.get("format") != FORMAT:
            raise Invalid("Неизвестный формат архива данных")
        credentials = get("credentials.json")
        archive_lists = get("lists.json")
        snap = Snapshot(settings=get("settings.json") or {},
                        credentials=credentials if isinstance(credentials, dict) else {},
                        hosts=get("hosts.json"), commands=get("commands.json"), toolbar=get("toolbar.json"),
                        cameras=get("cameras.json"), nodes=get("nodes.json"), web_users=get("web_users.json"),
                        lists=archive_lists if isinstance(archive_lists, dict) else None,
                        ssh_keys=get("ssh_keys.json"))
        for name in names:
            if name.startswith("tools/") and name.endswith(".json"):
                namespace = name[len("tools/"):-len(".json")]
                value = get(name)
                if isinstance(value, dict):
                    snap.tools[namespace] = value
    warnings: list[str] = []
    if manifest.get("secrets"):
        if not password:
            raise Invalid("Архив содержит пароли: укажите пароль экспорта")
        source = secrets.export_box(password, base64.b64decode(manifest.get("salt") or ""))
        snap = rewrap_snapshot(snap, source, box or secrets.store_box(), warnings)
        if warnings:
            raise Invalid("Неверный пароль экспорта")
    else:
        snap = rewrap_snapshot(snap, None, None, warnings)
    return manifest, snap, warnings


def import_archive(db: Database, content: bytes, *, password: str = "", modes: dict[str, str] | None = None,
                   resolution: dict[str, str] | None = None, tls_key: "TlsKey | None" = None) -> list[str]:
    """Импорт архива: разделы по режимам (как у переноса), данные инструментов - заменой. tls_key - ключ TLS
    ядра, который меняет импорт; None - у запроса нет прав на параметры машины, ключ архива пропускается."""
    from core.migration import KIND_FILES, SourceData, apply

    manifest, snap, warnings = read_archive(content, password, db.box)
    modes = dict(modes or {name: "replace" for name in SECTIONS})
    data = SourceData(KIND_FILES, "архив")
    in_archive = "settings" in manifest.get("sections", [])
    stored_key = tls_key_stored(snap.settings) if in_archive else ""
    snap.settings.pop(TLS_SECTION, None)
    data.settings = snap.settings if in_archive else None
    data.credentials = snap.credentials if in_archive else None
    # Камер (нод, пользователей, списков) в архиве нет - их нет и в источнике: замена
    # настроек очищает таблицы. Ключей SSH ядра нет только в архиве без пароля: они не меняются.
    data.cameras = (snap.cameras or []) if in_archive else None
    data.nodes = (snap.nodes or []) if in_archive else None
    data.web_users = (snap.web_users or []) if in_archive else None
    data.lists = {name: [] for name in lists.LISTS} | (snap.lists or {}) if in_archive else None
    data.ssh_keys = snap.ssh_keys if in_archive else None
    data.hosts = snap.hosts
    data.commands = snap.commands
    data.toolbar = snap.toolbar
    tools_mode = modes.pop("tools", "skip")
    # Ключ проверяется до записи: отказ (на хостах идёт работа с DNO Recovery) не оставляет половину импорта.
    new_key = _imported_tls_key(db, stored_key, modes.get("settings", "skip"), tls_key)
    report = apply(db, data, modes, resolution=resolution)
    if modes.get("settings", "skip") != "skip" and in_archive:
        report.append(_import_tls_key(stored_key, new_key, tls_key))
    if tools_mode != "skip" and snap.tools:
        report += write_snapshot(db, Snapshot(tools=snap.tools), {"tools"})
    return report + warnings


def _imported_tls_key(db: Database, stored: str, mode: str, tls_key: "TlsKey | None") -> str:
    """Ключ TLS архива (base64), который надо сделать действующим; пусто - ключ ядра остаётся прежним."""
    if not stored or tls_key is None or mode == "skip" or (mode == "missing" and db.read_settings()):
        return ""
    if mode == "merge" and tls_key.info()["custom"]:
        return ""
    raw = secrets.reveal(stored, TLS_PRIVATE_KEY, db.box)
    tls_key.check_raw(raw)
    return raw


def _import_tls_key(stored: str, raw: str, tls_key: "TlsKey | None") -> str:
    """Записать ключ TLS архива после остальных данных; вернуть строку отчёта."""
    if not stored:
        return "Ключ TLS ядра: в архиве его нет, оставлен прежний"
    if tls_key is None:
        return "Ключ TLS ядра: пропущен, его меняет только администратор"
    if not raw:
        return "Ключ TLS ядра: уже есть, не изменён"
    try:
        changed = tls_key.import_raw(raw)
    except CoreError as error:
        return f"Ключ TLS ядра не импортирован: {error.message}"
    return "Ключ TLS ядра: перенесён из архива" if changed else "Ключ TLS ядра: совпадает с ключом архива"


def archive_summary(content: bytes) -> dict[str, Any]:
    """Что в архиве (без пароля): манифест и найденные разделы."""
    try:
        archive = zipfile.ZipFile(io.BytesIO(content))
    except zipfile.BadZipFile:
        raise Invalid("Файл не является архивом данных программы") from None
    with archive:
        try:
            manifest = json.loads(archive.read("manifest.json").decode("utf-8"))
        except (KeyError, ValueError):
            raise Invalid("Неизвестный формат архива данных") from None
        names = archive.namelist()
    return {"manifest": manifest, "files": names}
