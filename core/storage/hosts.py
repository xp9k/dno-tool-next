"""Дерево хостов: таблицы `host_folders` и `hosts` базы (core/storage/host_tables.py).

Формат файла импорта и экспорта: список элементов. Хост - словарь с
ключами `name` и `host` и полями из HOST_FIELD_ORDER (другие поля импорт отбрасывает
с предупреждением, API отклоняет). Папка -
словарь `{"Имя": [элементы]}`; словарь с несколькими ключами-списками читается как
несколько папок подряд, записывается каждая папка отдельным словарём.

В API дерево отдаётся в явном виде: `{"kind": "folder", "name", "children"}` и
`{"kind": "host", "host": {...}}`.

Каждое изменение проверяется на копии, записывается в базу и только потом
применяется: при ошибке записи данные в памяти и ревизия остаются прежними.
Ссылка хоста на учётные данные проверяется при записи через API: запись должна
существовать (scope hosts).
"""

from __future__ import annotations

import copy
import logging
import sqlite3
import threading
from collections.abc import Callable, Iterator
from typing import Any

from core.errors import Conflict, Invalid, NotFound, StorageError
from core.storage.db import Database
from core.storage.host_tables import (  # noqa: F401 - HOST_FIELD_ORDER и ordered_host нужны снаружи
    HOST_FIELD_ORDER,
    FileHostCleaner,
    FolderEntry,
    HostEntry,
    Node,
    is_host_dict,
    known_credentials,
    new_iid,
    ordered_host,
    parse_items,
    read_tree,
    serialize,
    write_tree,
)
from protocol.hosts import (
    IMMUTABLE_FIELDS,
    REQUIRED_FIELDS,
    validate_folder_name,
    validate_host,
)

log = logging.getLogger(__name__)

# Колбэк изменения: (новая ревизия, вид изменения, подробности без секретов).
ChangeListener = Callable[[int, str, dict[str, Any]], None]


class _NothingToAdd(Exception):
    """Все хосты пачки уже есть в дереве: записывать нечего."""


class HostStore:
    def __init__(self, db: Database, on_change: ChangeListener | None = None) -> None:
        self._db = db
        self._lock = threading.RLock()
        self._tree: list[Node] = []
        self._revision = 0
        self._on_change = on_change
        self.load_error: str | None = None

    # --- Чтение базы ---------------------------------------------------------

    def load(self) -> None:
        """Прочитать дерево из таблиц базы.

        База только для чтения (схема новее программы) читается, но запись запрещена;
        повреждённая строка хоста не перезаписывается: человек должен её увидеть.
        """
        with self._lock:
            self.load_error = self._db.error
            try:
                self._tree = read_tree(self._db)
            except StorageError as exc:
                self.load_error = f"Не удалось прочитать список хостов: {exc.message}"
                log.error(self.load_error)
                self._tree = []

    def reload(self) -> None:
        """Перечитать дерево из базы (после переноса данных) и сообщить подписчикам."""
        with self._lock:
            self.load()
            self._revision += 1
            revision = self._revision
            listener = self._on_change
        if listener is not None:
            try:
                listener(revision, "reloaded", {})
            except Exception:  # noqa: BLE001
                log.exception("Ошибка обработчика изменения дерева хостов")

    # --- Снимки ---------------------------------------------------------------

    @property
    def revision(self) -> int:
        with self._lock:
            return self._revision

    def snapshot(self) -> tuple[int, list[dict[str, Any]]]:
        """Ревизия и дерево в виде API (независимая копия)."""
        with self._lock:
            return self._revision, self._to_api(self._tree)

    @classmethod
    def _to_api(cls, nodes: list[Node]) -> list[dict[str, Any]]:
        out = []
        for node in nodes:
            if isinstance(node, HostEntry):
                out.append({"kind": "host", "host": copy.deepcopy(node.data)})
            else:
                out.append(
                    {
                        "kind": "folder",
                        "name": node.name,
                        "children": cls._to_api(node.children),
                    }
                )
        return out

    def get(self, iid: str) -> dict[str, Any]:
        with self._lock:
            found = self._find_host(self._tree, iid)
            if found is None:
                raise NotFound(f"Хост {iid} не найден")
            return copy.deepcopy(found[1].data)

    def hosts(self) -> list[dict[str, Any]]:
        """Плоский список копий хостов в порядке дерева."""
        with self._lock:
            return [copy.deepcopy(h.data) for h in self._iter_hosts(self._tree)]

    def host_trails(self) -> dict[str, list[str]]:
        """Путь хоста по дереву списком: папки сверху вниз, последним - имя хоста."""
        trails: dict[str, list[str]] = {}

        def walk(nodes: list[Node], prefix: list[str]) -> None:
            for node in nodes:
                if isinstance(node, HostEntry):
                    trails[node.iid] = [*prefix, node.data.get("name") or node.iid]
                else:
                    walk(node.children, [*prefix, node.name])

        with self._lock:
            walk(self._tree, [])
        return trails

    def host_paths(self) -> dict[str, str]:
        """Полный путь хоста для подписей: «Папка / Подпапка / Имя»."""
        return {iid: " / ".join(trail) for iid, trail in self.host_trails().items()}

    @classmethod
    def _iter_hosts(cls, nodes: list[Node]) -> Iterator[HostEntry]:
        for node in nodes:
            if isinstance(node, HostEntry):
                yield node
            else:
                yield from cls._iter_hosts(node.children)

    # --- Изменения ----------------------------------------------------------

    def create_host(
        self, folder: list[str], data: dict[str, Any], expected: int | None
    ) -> tuple[int, dict[str, Any]]:
        if "iid" in data:
            raise Invalid("iid назначает ядро")
        host = ordered_host({**data, "iid": new_iid()})
        self._check_host({**data, "iid": host["iid"]})

        def change(tree: list[Node]) -> dict[str, Any]:
            self._folder_children(tree, folder).append(HostEntry(host))
            return {"action": "host_created", "iid": host["iid"]}

        revision = self._mutate(expected, change)
        return revision, copy.deepcopy(host)

    def update_host(
        self, iid: str, fields: dict[str, Any], expected: int | None
    ) -> tuple[int, dict[str, Any]]:
        for key in IMMUTABLE_FIELDS:
            if key in fields:
                raise Invalid(f"Поле {key} изменить нельзя")
        result: dict[str, Any] = {}

        def change(tree: list[Node]) -> dict[str, Any]:
            found = self._find_host(tree, iid)
            if found is None:
                raise NotFound(f"Хост {iid} не найден")
            entry = found[1]
            data = dict(entry.data)
            for key, value in fields.items():
                if value is None:
                    if key in REQUIRED_FIELDS:
                        raise Invalid(f"Поле {key} удалить нельзя")
                    data.pop(key, None)
                else:
                    data[key] = value
            self._check_host(data)
            data = ordered_host(data)
            entry.data = data
            result.update(data)
            return {"action": "host_updated", "iid": iid}

        revision = self._mutate(expected, change)
        return revision, copy.deepcopy(result)

    def move_host(
        self, iid: str, folder: list[str], expected: int | None
    ) -> tuple[int, dict[str, Any]]:
        moved: dict[str, Any] = {}

        def change(tree: list[Node]) -> dict[str, Any]:
            found = self._find_host(tree, iid)
            if found is None:
                raise NotFound(f"Хост {iid} не найден")
            siblings, entry = found
            target = self._folder_children(tree, folder)
            siblings.remove(entry)
            target.append(entry)
            moved.update(entry.data)
            return {"action": "host_moved", "iid": iid}

        revision = self._mutate(expected, change)
        return revision, copy.deepcopy(moved)

    def delete_host(self, iid: str, expected: int | None) -> int:
        def change(tree: list[Node]) -> dict[str, Any]:
            found = self._find_host(tree, iid)
            if found is None:
                raise NotFound(f"Хост {iid} не найден")
            found[0].remove(found[1])
            return {"action": "host_deleted", "iid": iid}

        return self._mutate(expected, change)

    def create_folder(self, path: list[str], expected: int | None) -> int:
        *parent, name = path
        error = validate_folder_name(name)
        if error:
            raise Invalid(error)

        def change(tree: list[Node]) -> dict[str, Any]:
            siblings = self._folder_children(tree, parent)
            if self._child_folder(siblings, name) is not None:
                raise Invalid(f"Папка «{name}» уже существует")
            siblings.append(FolderEntry(name))
            return {"action": "folder_created", "path": list(path)}

        return self._mutate(expected, change)

    def rename_folder(self, path: list[str], name: str, expected: int | None) -> int:
        error = validate_folder_name(name)
        if error:
            raise Invalid(error)

        def change(tree: list[Node]) -> dict[str, Any]:
            siblings = self._folder_children(tree, path[:-1])
            folder = self._child_folder(siblings, path[-1])
            if folder is None:
                raise NotFound(f"Папка «{'/'.join(path)}» не найдена")
            other = self._child_folder(siblings, name)
            if other is not None and other is not folder:
                raise Invalid(f"Папка «{name}» уже существует")
            folder.name = name
            return {"action": "folder_renamed", "path": list(path), "name": name}

        return self._mutate(expected, change)

    def delete_folder(
        self, path: list[str], recursive: bool, expected: int | None
    ) -> int:
        def change(tree: list[Node]) -> dict[str, Any]:
            siblings = self._folder_children(tree, path[:-1])
            folder = self._child_folder(siblings, path[-1])
            if folder is None:
                raise NotFound(f"Папка «{'/'.join(path)}» не найдена")
            if folder.children and not recursive:
                raise Invalid("Папка не пуста")
            siblings.remove(folder)
            return {"action": "folder_deleted", "path": list(path)}

        return self._mutate(expected, change)

    # --- Файлы списков (импорт и экспорт меню «Хосты») -------------------------------

    def export_file_data(self) -> list[Any]:
        """Дерево в формате hosts.json (Экспортировать список…)."""
        with self._lock:
            return serialize(self._tree)

    def import_file_data(self, raw: Any, expected: int | None,
                         report: list[str] | None = None) -> tuple[int, int]:
        """Заменить дерево содержимым файла формата hosts.json (Импортировать список…).

        Вернуть (ревизия, число хостов). Недостающие и повторяющиеся iid назначаются;
        неизвестные поля и ссылки на несуществующие учётные данные отбрасываются
        (предупреждения - в report).
        """
        if not isinstance(raw, list):
            raise Invalid("Файл списка хостов должен содержать JSON-массив")
        nodes = parse_items(raw, set(), [0])
        known = known_credentials(self._db)
        cleaner = FileHostCleaner(known)
        cleaner.clean_nodes(nodes)
        for host in self._iter_hosts(nodes):
            self._check_host(host.data, known)
        if report is not None:
            report.extend(cleaner.warnings())

        def change(tree: list[Node]) -> dict[str, Any]:
            tree[:] = nodes
            return {"action": "tree_replaced"}

        revision = self._mutate(expected, change)
        return revision, sum(1 for _ in self._iter_hosts(nodes))

    def merge_new_hosts(self, raw: list[Any], report: list[str] | None = None) -> tuple[int, int]:
        """Добавить из дерева формата hosts.json только хосты с новыми адресами
        (импорт comp-cab-setup: сравнение адреса без учёта регистра). Вернуть
        (ревизия, добавлено); ничего нового - ревизия прежняя. Поля приводятся к схеме,
        как при импорте файла (предупреждения - в report)."""
        with self._lock:
            known = {str(h.data.get("host", "")).strip().casefold() for h in self._iter_hosts(self._tree)}

        def fresh(nodes: list[Any]) -> list[Any]:
            out: list[Any] = []
            for node in nodes:
                if not isinstance(node, dict):
                    continue
                if is_host_dict(node):
                    if str(node["host"]).strip().casefold() not in known:
                        out.append(node)
                else:
                    for key, value in node.items():
                        kept = fresh(value if isinstance(value, list) else [])
                        if kept:
                            out.append({key: kept})
            return out

        new_nodes = parse_items(fresh(raw), set(), [0])
        added = sum(1 for _ in self._iter_hosts(new_nodes))
        if not added:
            return self.revision, 0
        known = known_credentials(self._db)
        cleaner = FileHostCleaner(known)
        cleaner.clean_nodes(new_nodes)
        for host in self._iter_hosts(new_nodes):
            self._check_host(host.data, known)
        if report is not None:
            report.extend(cleaner.warnings())

        def change(tree: list[Node]) -> dict[str, Any]:
            # Новые узлы - в конец дерева.
            seen = {h.iid for h in self._iter_hosts(tree)}
            for host in self._iter_hosts(new_nodes):
                if host.iid in seen:
                    host.data["iid"] = new_iid()
            tree.extend(new_nodes)
            return {"action": "hosts_imported"}

        return self._mutate(None, change), added

    def add_hosts_to_folder(self, folder: str, hosts: list[dict[str, Any]]
                            ) -> tuple[int, list[dict[str, Any]], list[dict[str, Any]]]:
        """Добавить хосты в конец папки одной записью.

        Папка - первая с этим именем при обходе дерева в глубину, иначе новая в корне.
        Хост с адресом, который уже есть в дереве, не добавляется и не переносится; проверка
        идёт под той же блокировкой, что и запись. Вернуть (ревизия, добавленные хосты с
        назначенными iid, пропущенные [{iid, host}] - уже существующие).
        """
        error = validate_folder_name(folder)
        if error:
            raise Invalid(error)
        prepared: list[dict[str, Any]] = []
        known = known_credentials(self._db)
        for data in hosts:
            if "iid" in data:
                raise Invalid("iid назначает ядро")
            host = {**data, "iid": new_iid()}
            self._check_host(host, known)
            prepared.append(ordered_host(host))
        created: list[dict[str, Any]] = []
        existing: list[dict[str, Any]] = []

        def change(tree: list[Node]) -> dict[str, Any]:
            known = {str(entry.data.get("host") or ""): entry.data.get("iid") for entry in self._iter_hosts(tree)}
            for host in prepared:
                address = str(host["host"])
                if address in known:
                    existing.append({"iid": known[address], "host": address})
                else:
                    known[address] = host["iid"]
                    created.append(host)
            if not created:
                raise _NothingToAdd()
            self._named_folder_children(tree, folder).extend(HostEntry(host) for host in created)
            return {"action": "hosts_imported"}

        try:
            revision = self._mutate(None, change)
        except _NothingToAdd:
            return self.revision, [], existing
        return revision, copy.deepcopy(created), existing

    def add_node_host(self, data: dict[str, Any], folder: str = "") -> dict[str, Any]:
        """Добавить хост по запросу подключившейся ноды: в конец папки (поиск как у
        `add_hosts_to_folder`, пусто - корень). Хост с тем же адресом (и портом, если он
        задан) уже есть - отказ. Вернуть хост с назначенным iid."""
        if "iid" in data:
            raise Invalid("iid назначает ядро")
        if folder:
            error = validate_folder_name(folder)
            if error:
                raise Invalid(error)
        host = {**data, "iid": new_iid()}
        self._check_host(host)
        host = ordered_host(host)

        def change(tree: list[Node]) -> dict[str, Any]:
            port = data.get("port")
            for entry in self._iter_hosts(tree):
                if entry.data.get("host") == host["host"] and (port is None or entry.data.get("port") == port):
                    raise Invalid(f"Устройство {host['host']} уже существует")
            target = self._named_folder_children(tree, folder) if folder else tree
            target.append(HostEntry(host))
            return {"action": "host_created", "iid": host["iid"]}

        self._mutate(None, change)
        return copy.deepcopy(host)

    def _named_folder_children(self, tree: list[Node], name: str) -> list[Node]:
        """Дети первой папки с именем при обходе в глубину; нет такой - новая папка в корне."""
        def find(nodes: list[Node]) -> FolderEntry | None:
            for node in nodes:
                if isinstance(node, FolderEntry):
                    if node.name == name:
                        return node
                    found = find(node.children)
                    if found is not None:
                        return found
            return None

        target = find(tree)
        if target is None:
            target = FolderEntry(name)
            tree.append(target)
        return target.children

    def validate_tree(self, tree_api: list[dict[str, Any]], credentials: set[str] | None = None) -> None:
        """Проверить дерево формата API, ничего не меняя (черновик мастера до записи).

        credentials - iid учётных данных, на которые можно ссылаться (None - сохранённые).
        """
        known = known_credentials(self._db) if credentials is None else set(credentials)
        self._from_api(copy.deepcopy(tree_api), set(), known)

    def replace_tree(self, tree_api: list[dict[str, Any]], expected: int | None) -> int:
        """Заменить дерево целиком (перетаскивание в клиенте, импорт)."""

        def change(tree: list[Node]) -> dict[str, Any]:
            seen: set[str] = set()
            tree[:] = self._from_api(tree_api, seen, known_credentials(self._db))
            return {"action": "tree_replaced"}

        return self._mutate(expected, change)

    def _from_api(self, items: list[dict[str, Any]], seen: set[str], known: set[str]) -> list[Node]:
        nodes: list[Node] = []
        names: set[str] = set()
        for item in items:
            if item.get("kind") == "host":
                data = dict(item.get("host") or {})
                if not data.get("iid"):
                    data["iid"] = new_iid()
                self._check_host(data, known)
                if data["iid"] in seen:
                    raise Invalid(f"iid {data['iid']} повторяется")
                seen.add(data["iid"])
                nodes.append(HostEntry(ordered_host(data)))
            elif item.get("kind") == "folder":
                name = item.get("name")
                error = validate_folder_name(name)
                if error:
                    raise Invalid(error)
                if name in names:
                    raise Invalid(f"Папка «{name}» повторяется")
                names.add(name)
                nodes.append(
                    FolderEntry(name, self._from_api(item.get("children") or [], seen, known))
                )
            else:
                raise Invalid("Неизвестный вид элемента дерева")
        return nodes

    # --- Внутреннее -----------------------------------------------------------

    def _mutate(
        self, expected: int | None, change: Callable[[list[Node]], dict[str, Any]]
    ) -> int:
        with self._lock:
            if self.load_error:
                raise StorageError(
                    f"{self.load_error}. Изменения не сохраняются, пока данные не исправлены (Помощь > Инструменты > Миграция или импорт списка)"
                )
            if expected is not None and expected != self._revision:
                raise Conflict("Дерево хостов изменилось", self._revision)
            work = copy.deepcopy(self._tree)
            details = change(work)
            try:
                with self._db.transaction() as conn:
                    write_tree(conn, work)
            except sqlite3.DatabaseError as exc:
                log.error("Не удалось записать список хостов: %s", exc)
                raise StorageError(f"Не удалось сохранить список хостов: {exc}") from exc
            except StorageError as exc:
                log.error("Не удалось записать список хостов: %s", exc.message)
                raise StorageError(f"Не удалось сохранить список хостов: {exc.message}") from exc
            self._tree = work
            self._revision += 1
            revision = self._revision
            listener = self._on_change
        if listener is not None:
            try:
                listener(revision, details.pop("action"), details)
            except Exception:  # noqa: BLE001 - подписчик не отменяет сохранённое изменение
                log.exception("Ошибка обработчика изменения дерева хостов")
        return revision

    def _check_host(self, data: dict[str, Any], known: set[str] | None = None) -> None:
        """Поля хоста и существование его учётных данных (known - iid учётных данных хостов)."""
        error = validate_host(data)
        if error:
            raise Invalid(error)
        credential = data.get("credential_iid")
        if credential is not None:
            if known is None:
                known = known_credentials(self._db)
            if credential not in known:
                raise Invalid("Учётные данные не найдены")

    # --- Удаление учётных данных -------------------------------------------------------

    def write_lock(self) -> threading.RLock:
        """Блокировка записи дерева: удаление учётных данных идёт под ней, чтобы запись
        дерева не вернула очищенную базой ссылку."""
        return self._lock

    def drop_credentials(self, iids: set[str]) -> None:
        """База очистила ссылки на удалённые учётные данные (ON DELETE SET NULL): то же в
        памяти; были ссылки - ревизия +1 и событие `credentials_removed`."""
        with self._lock:
            touched = [entry for entry in self._iter_hosts(self._tree) if entry.data.get("credential_iid") in iids]
            if not touched:
                return
            for entry in touched:
                entry.data = {key: value for key, value in entry.data.items() if key != "credential_iid"}
            self._revision += 1
            revision = self._revision
            listener = self._on_change
        if listener is not None:
            try:
                listener(revision, "credentials_removed", {"iids": [entry.iid for entry in touched]})
            except Exception:  # noqa: BLE001
                log.exception("Ошибка обработчика изменения дерева хостов")

    @staticmethod
    def _child_folder(siblings: list[Node], name: str) -> FolderEntry | None:
        for node in siblings:
            if isinstance(node, FolderEntry) and node.name == name:
                return node
        return None

    def _folder_children(self, tree: list[Node], path: list[str]) -> list[Node]:
        nodes = tree
        for depth, name in enumerate(path):
            folder = self._child_folder(nodes, name)
            if folder is None:
                raise NotFound(f"Папка «{'/'.join(path[: depth + 1])}» не найдена")
            nodes = folder.children
        return nodes

    @classmethod
    def _find_host(
        cls, nodes: list[Node], iid: str
    ) -> tuple[list[Node], HostEntry] | None:
        for node in nodes:
            if isinstance(node, HostEntry):
                if node.data.get("iid") == iid:
                    return nodes, node
            else:
                found = cls._find_host(node.children, iid)
                if found is not None:
                    return found
        return None
