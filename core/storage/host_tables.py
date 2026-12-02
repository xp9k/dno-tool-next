"""Дерево хостов в таблицах базы.

Папки - таблица `host_folders`, хосты - `hosts`. Папки и хосты одного родителя
нумеруются одним рядом `position`, поэтому порядок вперемешку сохраняется. Каждое поле
хоста - свой типизированный столбец (HOST_FIELD_ORDER); NULL - поля у хоста нет. Других
полей схема не хранит: API их отклоняет, импорт файла отбрасывает с предупреждением.
`credential_iid` ссылается на учётные данные: их удаление очищает ссылку (ON DELETE SET NULL).

`hosts.iid` - цель внешних ключей данных инструментов: строка хоста удаляется только
вместе с хостом, и его данные уходят каскадом. Поэтому запись дерева сравнивает хосты по
iid (обновление на месте), а не переписывает таблицу. Идентификаторы папок внутренние и
наружу не выходят: папки переписываются целиком, внешние ключи на них отложены до
конца транзакции.

Формат файла (импорт, экспорт, перенос): список элементов, хост - словарь с `name` и
`host`, папка - `{"Имя": [элементы]}`.
"""

from __future__ import annotations

import logging
import sqlite3
import time
import uuid
from dataclasses import dataclass, field
from typing import TYPE_CHECKING, Any

from protocol.hosts import HOST_FIELD_ORDER

if TYPE_CHECKING:
    from core.storage.db import Database

log = logging.getLogger(__name__)

# Столбцы полей хоста (кроме iid) в порядке HOST_FIELD_ORDER.
DATA_COLUMNS = tuple(name for name in HOST_FIELD_ORDER if name != "iid")
# Логические поля: в базе 0/1, наружу - true/false.
BOOL_COLUMNS = frozenset({"use_sudo"})

TABLES_SQL = (
    """
    CREATE TABLE IF NOT EXISTS host_folders (
        id INTEGER PRIMARY KEY,
        parent_id INTEGER REFERENCES host_folders(id) DEFERRABLE INITIALLY DEFERRED,
        position INTEGER NOT NULL,
        name TEXT NOT NULL
    )
    """,
    """
    CREATE TABLE IF NOT EXISTS hosts (
        iid TEXT PRIMARY KEY,
        folder_id INTEGER REFERENCES host_folders(id) DEFERRABLE INITIALLY DEFERRED,
        position INTEGER NOT NULL,
        name TEXT NOT NULL,
        host TEXT NOT NULL,
        port INTEGER CHECK (port BETWEEN 1 AND 65535),
        credential_iid TEXT REFERENCES credentials(iid) ON DELETE SET NULL,
        mac_address TEXT,
        vnc_port INTEGER CHECK (vnc_port BETWEEN 1 AND 65535),
        thumbnail_backend TEXT CHECK (thumbnail_backend IN ('veyon', 'vnc')),
        use_sudo INTEGER CHECK (use_sudo IN (0, 1)),
        locale TEXT,
        revision INTEGER NOT NULL DEFAULT 1,
        updated_at REAL NOT NULL
    )
    """,
    "CREATE INDEX IF NOT EXISTS host_folders_parent ON host_folders(parent_id, position)",
    "CREATE INDEX IF NOT EXISTS hosts_folder ON hosts(folder_id, position)",
    "CREATE INDEX IF NOT EXISTS hosts_address ON hosts(host COLLATE NOCASE)",
    "CREATE INDEX IF NOT EXISTS hosts_name ON hosts(name)",
    "CREATE INDEX IF NOT EXISTS hosts_credential ON hosts(credential_iid)",
)


def ordered_host(data: dict[str, Any]) -> dict[str, Any]:
    """Поля хоста в порядке HOST_FIELD_ORDER, без пустых (None)."""
    return {key: data[key] for key in HOST_FIELD_ORDER if data.get(key) is not None}


@dataclass
class HostEntry:
    data: dict[str, Any]

    @property
    def iid(self) -> str:
        return self.data["iid"]


@dataclass
class FolderEntry:
    name: str
    children: list["Node"] = field(default_factory=list)


Node = HostEntry | FolderEntry


def new_iid() -> str:
    return uuid.uuid4().hex


def is_host_dict(item: dict) -> bool:
    return "name" in item and "host" in item


class FileHostCleaner:
    """Хосты из файла (импорт списка, перенос, архив) под схему таблицы.

    Неизвестные поля и значения null отбрасываются, ссылка на несуществующие учётные
    данные очищается; предупреждения собираются по полям, а не по каждому хосту.
    known_credentials - iid учётных данных хостов (None - ссылки не проверяются).
    """

    def __init__(self, known_credentials: set[str] | None = None) -> None:
        self.known_credentials = known_credentials
        self._dropped: dict[str, int] = {}
        self._cleared = 0

    def clean(self, data: dict[str, Any]) -> dict[str, Any]:
        out: dict[str, Any] = {}
        for key, value in data.items():
            if key not in HOST_FIELD_ORDER:
                self._dropped[str(key)] = self._dropped.get(str(key), 0) + 1
            elif value is not None and not (key == "credential_iid" and value == ""):
                out[key] = value
        credential = out.get("credential_iid")
        if (credential is not None and self.known_credentials is not None
                and credential not in self.known_credentials):
            out.pop("credential_iid")
            self._cleared += 1
        return out

    def clean_nodes(self, nodes: list["Node"]) -> list["Node"]:
        for host in iter_hosts(nodes):
            host.data = self.clean(host.data)
        return nodes

    def warnings(self) -> list[str]:
        out = [f"Поле хоста «{name}» не поддерживается и отброшено (хостов: {count})"
               for name, count in self._dropped.items()]
        if self._cleared:
            out.append(f"Учётные данные хоста не найдены, ссылка очищена (хостов: {self._cleared})")
        return out


# --- Формат файла --------------------------------------------------------------------

def parse_items(raw: Any, seen: set[str] | None = None, fixed: list[int] | None = None) -> list[Node]:
    """Узлы из формата файла; недостающие и повторяющиеся iid назначаются (счёт - в fixed[0])."""
    seen = set() if seen is None else seen
    fixed = [0] if fixed is None else fixed
    nodes: list[Node] = []
    if not isinstance(raw, list):
        raw = [raw]
    for item in raw:
        if not isinstance(item, dict):
            log.warning("Список хостов: пропущен элемент %r", type(item).__name__)
            continue
        if is_host_dict(item):
            data = dict(item)
            iid = data.get("iid")
            if not isinstance(iid, str) or not iid or iid in seen:
                data["iid"] = new_iid()
                fixed[0] += 1
            seen.add(data["iid"])
            nodes.append(HostEntry(data))
            continue
        for name, value in item.items():
            if isinstance(value, list):
                nodes.append(FolderEntry(str(name), parse_items(value, seen, fixed)))
            else:
                log.warning("Список хостов: пропущено поле папки %r", name)
    return nodes


def serialize(nodes: list[Node]) -> list[Any]:
    """Узлы в формате файла."""
    out: list[Any] = []
    for node in nodes:
        if isinstance(node, HostEntry):
            out.append(ordered_host(node.data))
        else:
            out.append({node.name: serialize(node.children)})
    return out


def iter_hosts(nodes: list[Node]):
    for node in nodes:
        if isinstance(node, HostEntry):
            yield node
        else:
            yield from iter_hosts(node.children)


# --- Таблицы -------------------------------------------------------------------------

def create_tables(conn: sqlite3.Connection) -> None:
    for statement in TABLES_SQL:
        conn.execute(statement)


def _column_values(data: dict[str, Any]) -> tuple:
    """Значения столбцов DATA_COLUMNS для хоста (логические - 0/1)."""
    values = []
    for name in DATA_COLUMNS:
        value = data.get(name)
        if name in BOOL_COLUMNS and value is not None:
            value = int(bool(value))
        values.append(value)
    return tuple(values)


_SET_COLUMNS = ", ".join(f"{name}=?" for name in DATA_COLUMNS)
_INSERT_SQL = (f"INSERT INTO hosts(iid, folder_id, position, {', '.join(DATA_COLUMNS)}, updated_at) "
               f"VALUES(?, ?, ?, {', '.join('?' * len(DATA_COLUMNS))}, ?)")


def write_tree(conn: sqlite3.Connection, nodes: list[Node]) -> None:
    """Записать дерево в таблицы внутри уже открытой транзакции.

    Хосты обновляются на месте по iid (данные инструментов по ним сохраняются), хосты,
    которых в дереве нет, удаляются (их данные - каскадом), папки переписываются.
    """
    now = time.time()
    columns = ", ".join(DATA_COLUMNS)
    existing = {row[0]: (row[1], row[2], tuple(row[3:]))
                for row in conn.execute(f"SELECT iid, folder_id, position, {columns} FROM hosts")}
    folders: list[tuple[int, int | None, int, str]] = []
    hosts: dict[str, tuple[int | None, int, tuple]] = {}

    def walk(items: list[Node], parent: int | None) -> None:
        for position, node in enumerate(items):
            if isinstance(node, HostEntry):
                hosts[node.iid] = (parent, position, _column_values(node.data))
            else:
                folder_id = len(folders) + 1
                folders.append((folder_id, parent, position, node.name))
                walk(node.children, folder_id)

    walk(nodes, None)
    conn.execute("DELETE FROM host_folders")
    conn.executemany("INSERT INTO host_folders(id, parent_id, position, name) VALUES(?, ?, ?, ?)", folders)
    for iid, (folder_id, position, values) in hosts.items():
        old = existing.get(iid)
        if old is None:
            conn.execute(_INSERT_SQL, (iid, folder_id, position, *values, now))
        elif old != (folder_id, position, values):
            changed = old[2] != values
            conn.execute(
                f"UPDATE hosts SET folder_id=?, position=?, {_SET_COLUMNS}, revision=revision+?, "
                "updated_at=CASE WHEN ? THEN ? ELSE updated_at END WHERE iid=?",
                (folder_id, position, *values, int(changed), int(changed), now, iid),
            )
    removed = [(iid,) for iid in existing if iid not in hosts]
    conn.executemany("DELETE FROM hosts WHERE iid=?", removed)


def _rows(source: "Database | sqlite3.Connection", sql: str) -> list[tuple]:
    if isinstance(source, sqlite3.Connection):
        return source.execute(sql).fetchall()
    return source.query(sql)


def _host_from_row(iid: str, values: tuple) -> dict[str, Any]:
    data: dict[str, Any] = {"iid": iid}
    for name, value in zip(DATA_COLUMNS, values):
        if value is None:
            continue
        data[name] = bool(value) if name in BOOL_COLUMNS else value
    return data


def read_tree(source: "Database | sqlite3.Connection") -> list[Node]:
    """Дерево из таблиц базы (или соединения с базой другой копии программы)."""
    folders = _rows(source, "SELECT id, parent_id, position, name FROM host_folders ORDER BY id")
    hosts = _rows(source, f"SELECT iid, folder_id, position, {', '.join(DATA_COLUMNS)} FROM hosts ORDER BY rowid")
    folder_ids = {row[0] for row in folders}
    # родитель -> [(позиция, вид, порядок, узел)]
    children: dict[int | None, list[tuple[int, int, Any, Node]]] = {}
    nodes: dict[int, FolderEntry] = {}
    for folder_id, parent_id, position, name in folders:
        node = FolderEntry(str(name))
        nodes[folder_id] = node
        parent = parent_id if parent_id in folder_ids and parent_id != folder_id else None
        children.setdefault(parent, []).append((position, 0, folder_id, node))
    for iid, folder_id, position, *values in hosts:
        parent = folder_id if folder_id in folder_ids else None
        host = HostEntry(_host_from_row(iid, tuple(values)))
        children.setdefault(parent, []).append((position, 1, len(children.get(parent, ())), host))

    visited: set[int] = set()

    def build(parent: int | None) -> list[Node]:
        out: list[Node] = []
        # Порядок: позиция, затем папка раньше хоста, затем id папки или порядок строк хоста.
        for _position, kind, order, node in sorted(children.get(parent, []), key=lambda item: item[:3]):
            if kind == 0:
                if order in visited:
                    continue
                visited.add(order)
                node.children = build(order)
            out.append(node)
        return out

    tree = build(None)
    # Папки, до которых нельзя дойти от корня (цикл родителей после правки в обход ядра), - в корень.
    for folder_id, node in nodes.items():
        if folder_id not in visited:
            log.warning("Список хостов: папка «%s» вне дерева, перенесена в корень", node.name)
            visited.add(folder_id)
            node.children = build(folder_id)
            tree.append(node)
    return tree


# --- Обходные писатели (перенос, экспорт, импорт, помощники тестов) -----------------

def has_hosts(db: "Database") -> bool:
    """В базе есть папки или хосты."""
    return bool(db.query("SELECT 1 FROM hosts LIMIT 1") or db.query("SELECT 1 FROM host_folders LIMIT 1"))


def read_file_data(db: "Database") -> list[Any] | None:
    """Дерево в формате файла; пустое дерево - None (как отсутствующий файл)."""
    if not has_hosts(db):
        return None
    return serialize(read_tree(db))


def known_credentials(source: "Database | sqlite3.Connection") -> set[str]:
    """iid учётных данных хостов: на них могут ссылаться хосты."""
    return {row[0] for row in _rows(source, "SELECT iid FROM credentials WHERE scope='hosts'")}


def write_file_data(db: "Database", raw: Any, report: list[str] | None = None) -> int:
    """Заменить дерево содержимым формата файла (None - пустое дерево); вернуть число хостов.

    Недостающие и повторяющиеся iid назначаются, поля приводятся к схеме (FileHostCleaner,
    предупреждения - в report). Внутри внешней транзакции запись идёт в ней.
    """
    nodes = parse_items(raw) if raw is not None else []
    cleaner = FileHostCleaner(known_credentials(db))
    cleaner.clean_nodes(nodes)
    if report is not None:
        report.extend(cleaner.warnings())
    with db.transaction() as conn:
        write_tree(conn, nodes)
    return sum(1 for _ in iter_hosts(nodes))
