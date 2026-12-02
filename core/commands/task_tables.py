"""Дерево задач в таблицах базы.

Папки - таблица task_folders, задачи - tasks, шаги - task_steps, параметры - task_params,
связи обработчиков Ansible - task_ansible_links (notify и listen). Папки и задачи одного
родителя нумеруются одним рядом position, поэтому порядок вперемешку сохраняется. Каждое
поле задачи - свой столбец; NULL - поля у задачи нет. Других полей схема не хранит:
API их отклоняет (TaskCleaner(strict=True)), импорт файла отбрасывает с предупреждением.

tasks.iid - цель внешних ключей кнопок пользовательских панелей: строка задачи удаляется
только вместе с задачей, и её кнопки уходят каскадом. Поэтому запись дерева сравнивает
задачи по iid (обновление на месте), а не переписывает таблицу. Идентификаторы папок
внутренние: папки переписываются целиком, внешние ключи на них отложены до конца транзакции.

Формат дерева (API, редактор, задания, файл commands.json): список элементов, задача -
словарь с name и commands, папка - {"Имя": [элементы]}. Шаг - {"type", "text"} и для SSH
необязательные background и desktop_session; строка шага прежнего вида становится словарём
с типом по префиксу, флаг desktop_session задачи переходит в её SSH-шаги.
"""

from __future__ import annotations

import copy
import sqlite3
from typing import TYPE_CHECKING, Any

from core.commands.schema import is_category, is_task, task_error
from core.errors import Invalid

if TYPE_CHECKING:
    from core.storage.db import Database

# Известные поля задачи и шага (desktop_session задачи принимается и переносится в шаги).
TASK_FIELDS = ("iid", "name", "description", "commands", "params", "timeout", "session", "desktop_session",
               "ansible_source", "ansible_name", "ansible_play", "ansible_handler", "ansible_notify",
               "ansible_listen")
STEP_FIELDS = ("type", "text", "background", "desktop_session")
# Столбцы задачи (кроме iid, папки и позиции).
TASK_COLUMNS = ("name", "description", "timeout", "session", "ansible_source", "ansible_name", "ansible_play",
                "ansible_handler")
BOOL_COLUMNS = frozenset({"session", "ansible_handler"})
ANSIBLE_TEXT = ("ansible_source", "ansible_name", "ansible_play")
LINK_KINDS = (("notify", "ansible_notify"), ("listen", "ansible_listen"))

TABLES_SQL = (
    """
    CREATE TABLE IF NOT EXISTS task_folders (
        id INTEGER PRIMARY KEY,
        parent_id INTEGER REFERENCES task_folders(id) DEFERRABLE INITIALLY DEFERRED,
        position INTEGER NOT NULL,
        name TEXT NOT NULL
    )
    """,
    """
    CREATE TABLE IF NOT EXISTS tasks (
        iid TEXT PRIMARY KEY,
        folder_id INTEGER REFERENCES task_folders(id) DEFERRABLE INITIALLY DEFERRED,
        position INTEGER NOT NULL,
        name TEXT NOT NULL CHECK (trim(name) != ''),
        description TEXT,
        timeout REAL CHECK (timeout >= 0),
        session INTEGER CHECK (session IN (0, 1)),
        ansible_source TEXT,
        ansible_name TEXT,
        ansible_play TEXT,
        ansible_handler INTEGER CHECK (ansible_handler IN (0, 1))
    )
    """,
    """
    CREATE TABLE IF NOT EXISTS task_steps (
        task_iid TEXT NOT NULL REFERENCES tasks(iid) ON DELETE CASCADE,
        position INTEGER NOT NULL,
        type TEXT NOT NULL CHECK (type IN ('ssh', 'sftp', 'local')),
        text TEXT NOT NULL,
        background INTEGER CHECK (background IN (0, 1)),
        desktop_session INTEGER CHECK (desktop_session IN (0, 1)),
        PRIMARY KEY (task_iid, position),
        CHECK (type = 'ssh' OR (background IS NULL AND desktop_session IS NULL))
    )
    """,
    """
    CREATE TABLE IF NOT EXISTS task_params (
        task_iid TEXT NOT NULL REFERENCES tasks(iid) ON DELETE CASCADE,
        position INTEGER NOT NULL,
        name TEXT NOT NULL,
        PRIMARY KEY (task_iid, position)
    )
    """,
    """
    CREATE TABLE IF NOT EXISTS task_ansible_links (
        task_iid TEXT NOT NULL REFERENCES tasks(iid) ON DELETE CASCADE,
        kind TEXT NOT NULL CHECK (kind IN ('notify', 'listen')),
        position INTEGER NOT NULL,
        name TEXT NOT NULL,
        PRIMARY KEY (task_iid, kind, position)
    )
    """,
    "CREATE INDEX IF NOT EXISTS task_folders_parent ON task_folders(parent_id, position)",
    "CREATE INDEX IF NOT EXISTS tasks_folder ON tasks(folder_id, position)",
)

_TASK_SQL = ", ".join(TASK_COLUMNS)


def _number(value: Any) -> int | float:
    """Таймаут: целое число секунд остаётся целым (столбец REAL)."""
    value = float(value)
    return int(value) if value.is_integer() and abs(value) < 2 ** 53 else value


def _ansible_lists(task: dict[str, Any], links: dict[str, list[str]]) -> None:
    """Списки notify и listen: у задачи из Ansible - всегда оба, у прочих - только непустые."""
    if any(field in task for field in (*ANSIBLE_TEXT, "ansible_handler")) or any(links.values()):
        task.update(links)


class TaskCleaner:
    """Дерево задач под схему таблиц.

    strict=True (API): неизвестное поле задачи или шага - Invalid. strict=False (импорт файла,
    перенос, архив): неизвестные поля отбрасываются, счёт - в warnings(); задачи с ошибкой
    формата остаются как есть (их отбрасывает слияние или отклоняет проверка дерева).
    Дерево на входе уже проверено validate_command_tree (кроме нестрогого режима).
    """

    def __init__(self, strict: bool) -> None:
        self.strict = strict
        self._dropped: dict[tuple[str, str], int] = {}

    def tree(self, items: Any, path: tuple[str, ...] = ()) -> list[Any]:
        out: list[Any] = []
        for item in items if isinstance(items, list) else []:
            if is_task(item):
                if not self.strict and task_error(item):
                    out.append(copy.deepcopy(item))
                else:
                    out.append(self.task(item, "/".join([*path, str(item.get("name") or "без имени")])))
            elif is_category(item):
                name, children = next(iter(item.items()))
                out.append({name: self.tree(children, (*path, str(name)))})
            else:
                out.append(copy.deepcopy(item))
        return out

    def task(self, raw: dict[str, Any], where: str) -> dict[str, Any]:
        self._check(raw, TASK_FIELDS, "задачи", where)
        steps = [self.step(step, where, number) for number, step in enumerate(raw["commands"], 1)]
        if "desktop_session" in raw:
            for step in steps:
                if step["type"] == "ssh":
                    step.setdefault("desktop_session", bool(raw["desktop_session"]))
        task: dict[str, Any] = {}
        if raw.get("iid"):
            task["iid"] = raw["iid"]
        task["name"] = raw["name"]
        if raw.get("description") is not None:
            task["description"] = raw["description"]
        task["commands"] = steps
        task["params"] = [str(name) for name in raw.get("params") or []]
        if raw.get("timeout") is not None:
            task["timeout"] = _number(raw["timeout"])
        if raw.get("session") is not None:
            task["session"] = bool(raw["session"])
        for field in ANSIBLE_TEXT:
            if raw.get(field) is not None:
                task[field] = str(raw[field])
        if raw.get("ansible_handler") is not None:
            task["ansible_handler"] = bool(raw["ansible_handler"])
        _ansible_lists(task, {field: [str(name) for name in raw.get(field) or []] for _kind, field in LINK_KINDS})
        return task

    def step(self, raw: Any, where: str, number: int) -> dict[str, Any]:
        if isinstance(raw, str):
            kind = "sftp" if raw.startswith("sftp") else "local" if raw.startswith("local") else "ssh"
            return {"type": kind, "text": raw}
        self._check(raw, STEP_FIELDS, "шага", where, number)
        step: dict[str, Any] = {"type": raw.get("type", "ssh"), "text": raw.get("text", "")}
        if step["type"] == "ssh":
            for field in ("background", "desktop_session"):
                if raw.get(field) is not None:
                    step[field] = bool(raw[field])
        return step

    def _check(self, raw: dict[str, Any], known: tuple[str, ...], what: str, where: str, step: int = 0) -> None:
        for key in raw:
            if key in known:
                continue
            if self.strict:
                suffix = f", шаг {step}" if step else ""
                raise Invalid(f"Поле {key} не поддерживается (задача «{where}»{suffix})")
            self._dropped[(what, str(key))] = self._dropped.get((what, str(key)), 0) + 1

    def warnings(self) -> list[str]:
        return [f"Поле {what} «{key}» не поддерживается и отброшено ({'задач' if what == 'задачи' else 'шагов'}: {count})"
                for (what, key), count in self._dropped.items()]


# --- Таблицы -------------------------------------------------------------------------

def create_tables(conn: sqlite3.Connection) -> None:
    for statement in TABLES_SQL:
        conn.execute(statement)


def _rows(source: "Database | sqlite3.Connection", sql: str, params: Any = ()) -> list[tuple]:
    if isinstance(source, sqlite3.Connection):
        return source.execute(sql, params).fetchall()
    return source.query(sql, params)


def _row_values(task: dict[str, Any]) -> tuple:
    values = []
    for name in TASK_COLUMNS:
        value = task.get(name)
        if name in BOOL_COLUMNS and value is not None:
            value = int(bool(value))
        elif name == "timeout" and value is not None:
            value = float(value)
        values.append(value)
    return tuple(values)


def _children(task: dict[str, Any]) -> tuple[tuple, tuple, tuple]:
    """(шаги, параметры, связи) задачи в виде строк дочерних таблиц."""
    steps = tuple(
        (step["type"], step["text"],
         None if step.get("background") is None else int(step["background"]),
         None if step.get("desktop_session") is None else int(step["desktop_session"]))
        for step in task["commands"])
    params = tuple(task.get("params") or ())
    links = tuple((kind, tuple(task.get(field) or ())) for kind, field in LINK_KINDS)
    return steps, params, links


def _read_children(source: "Database | sqlite3.Connection") -> dict[str, tuple[tuple, tuple, tuple]]:
    steps: dict[str, list[tuple]] = {}
    for iid, kind, text, background, desktop in _rows(
            source, "SELECT task_iid, type, text, background, desktop_session FROM task_steps "
                    "ORDER BY task_iid, position"):
        steps.setdefault(iid, []).append((kind, text, background, desktop))
    params: dict[str, list[str]] = {}
    for iid, name in _rows(source, "SELECT task_iid, name FROM task_params ORDER BY task_iid, position"):
        params.setdefault(iid, []).append(name)
    links: dict[tuple[str, str], list[str]] = {}
    for iid, kind, name in _rows(source, "SELECT task_iid, kind, name FROM task_ansible_links "
                                         "ORDER BY task_iid, kind, position"):
        links.setdefault((iid, kind), []).append(name)
    out: dict[str, tuple[tuple, tuple, tuple]] = {}
    for iid in {*steps, *params, *(key[0] for key in links)}:
        out[iid] = (tuple(steps.get(iid, ())), tuple(params.get(iid, ())),
                    tuple((kind, tuple(links.get((iid, kind), ()))) for kind, _field in LINK_KINDS))
    return out


_EMPTY_CHILDREN = ((), (), tuple((kind, ()) for kind, _field in LINK_KINDS))


def write_tree(conn: sqlite3.Connection, items: list[Any]) -> set[str]:
    """Записать дерево (форма TaskCleaner, у всех задач есть iid) внутри открытой транзакции.

    Задачи обновляются на месте по iid, отсутствующие удаляются (их кнопки панелей - каскадом),
    папки переписываются. Возвращает iid удалённых задач.
    """
    existing = {row[0]: (row[1], row[2], tuple(row[3:]))
                for row in conn.execute(f"SELECT iid, folder_id, position, {_TASK_SQL} FROM tasks")}
    old_children = _read_children(conn)
    folders: list[tuple[int, int | None, int, str]] = []
    tasks: dict[str, tuple[int | None, int, tuple, tuple]] = {}

    def walk(nodes: list[Any], parent: int | None) -> None:
        for position, node in enumerate(nodes):
            if is_task(node):
                tasks[node["iid"]] = (parent, position, _row_values(node), _children(node))
            else:
                name, children = next(iter(node.items()))
                folder_id = len(folders) + 1
                folders.append((folder_id, parent, position, str(name)))
                walk(children, folder_id)

    walk(items, None)
    conn.execute("DELETE FROM task_folders")
    conn.executemany("INSERT INTO task_folders(id, parent_id, position, name) VALUES(?, ?, ?, ?)", folders)
    removed = {iid for iid in existing if iid not in tasks}
    conn.executemany("DELETE FROM tasks WHERE iid=?", [(iid,) for iid in removed])
    marks = ", ".join("?" * len(TASK_COLUMNS))
    updates = ", ".join(f"{name}=?" for name in TASK_COLUMNS)
    for iid, (folder_id, position, values, children) in tasks.items():
        old = existing.get(iid)
        if old is None:
            conn.execute(f"INSERT INTO tasks(iid, folder_id, position, {_TASK_SQL}) VALUES(?, ?, ?, {marks})",
                         (iid, folder_id, position, *values))
        elif old != (folder_id, position, values):
            conn.execute(f"UPDATE tasks SET folder_id=?, position=?, {updates} WHERE iid=?",
                         (folder_id, position, *values, iid))
        if old is not None and old_children.get(iid, _EMPTY_CHILDREN) == children:
            continue
        if old is not None:
            for table in ("task_steps", "task_params", "task_ansible_links"):
                conn.execute(f"DELETE FROM {table} WHERE task_iid=?", (iid,))
        steps, params, links = children
        conn.executemany(
            "INSERT INTO task_steps(task_iid, position, type, text, background, desktop_session) "
            "VALUES(?, ?, ?, ?, ?, ?)", [(iid, number, *step) for number, step in enumerate(steps)])
        conn.executemany("INSERT INTO task_params(task_iid, position, name) VALUES(?, ?, ?)",
                         [(iid, number, name) for number, name in enumerate(params)])
        conn.executemany("INSERT INTO task_ansible_links(task_iid, kind, position, name) VALUES(?, ?, ?, ?)",
                         [(iid, kind, number, name) for kind, names in links for number, name in enumerate(names)])
    return removed


def _task_from_row(iid: str, values: tuple, children: tuple[tuple, tuple, tuple]) -> dict[str, Any]:
    row = dict(zip(TASK_COLUMNS, values))
    steps, params, links = children
    task: dict[str, Any] = {"iid": iid, "name": row["name"]}
    if row["description"] is not None:
        task["description"] = row["description"]
    commands = []
    for kind, text, background, desktop in steps:
        step: dict[str, Any] = {"type": kind, "text": text}
        if background is not None:
            step["background"] = bool(background)
        if desktop is not None:
            step["desktop_session"] = bool(desktop)
        commands.append(step)
    task["commands"] = commands
    task["params"] = list(params)
    if row["timeout"] is not None:
        task["timeout"] = _number(row["timeout"])
    if row["session"] is not None:
        task["session"] = bool(row["session"])
    for field in ANSIBLE_TEXT:
        if row[field] is not None:
            task[field] = row[field]
    if row["ansible_handler"] is not None:
        task["ansible_handler"] = bool(row["ansible_handler"])
    named = dict(links)
    _ansible_lists(task, {field: list(named.get(kind, ())) for kind, field in LINK_KINDS})
    return task


def read_tree(source: "Database | sqlite3.Connection") -> list[Any]:
    """Дерево из таблиц базы (или соединения с базой другой копии программы)."""
    folders = _rows(source, "SELECT id, parent_id, position, name FROM task_folders ORDER BY id")
    rows = _rows(source, f"SELECT iid, folder_id, position, {_TASK_SQL} FROM tasks ORDER BY rowid")
    children_of = _read_children(source)
    folder_ids = {row[0] for row in folders}
    # родитель -> [(позиция, вид, порядок, id папки или задача)]
    children: dict[int | None, list[tuple[int, int, Any, Any]]] = {}
    names: dict[int, str] = {}
    for folder_id, parent_id, position, name in folders:
        names[folder_id] = str(name)
        parent = parent_id if parent_id in folder_ids and parent_id != folder_id else None
        children.setdefault(parent, []).append((position, 0, folder_id, folder_id))
    for iid, folder_id, position, *values in rows:
        parent = folder_id if folder_id in folder_ids else None
        task = _task_from_row(iid, tuple(values), children_of.get(iid, _EMPTY_CHILDREN))
        children.setdefault(parent, []).append((position, 1, len(children.get(parent, ())), task))

    visited: set[int] = set()

    def build(parent: int | None) -> list[Any]:
        out: list[Any] = []
        for _position, kind, order, node in sorted(children.get(parent, []), key=lambda item: item[:3]):
            if kind == 0:
                if order in visited:
                    continue
                visited.add(order)
                out.append({names[order]: build(order)})
            else:
                out.append(node)
        return out

    tree = build(None)
    # Папки, до которых нельзя дойти от корня (цикл родителей после правки в обход ядра), - в корень.
    for folder_id in names:
        if folder_id not in visited:
            visited.add(folder_id)
            tree.append({names[folder_id]: build(folder_id)})
    return tree


def task_iids(source: "Database | sqlite3.Connection") -> set[str]:
    return {row[0] for row in _rows(source, "SELECT iid FROM tasks")}


# --- Обходные писатели (перенос, экспорт, импорт, помощники тестов) -----------------

def has_tasks(source: "Database | sqlite3.Connection") -> bool:
    """В базе есть задачи или папки задач (нет ни того, ни другого - задач нет)."""
    return bool(_rows(source, "SELECT 1 FROM tasks LIMIT 1") or _rows(source, "SELECT 1 FROM task_folders LIMIT 1"))


def read_file_data(source: "Database | sqlite3.Connection") -> list[Any] | None:
    """Дерево в формате файла; задач нет - None (как отсутствующий файл)."""
    if not has_tasks(source):
        return None
    return read_tree(source)


def drop_invalid(items: Any, report: list[str], path: tuple[str, ...] = ()) -> list[Any]:
    """Дерево без задач с ошибкой формата и посторонних элементов (их имена - в report)."""
    out: list[Any] = []
    for item in items if isinstance(items, list) else []:
        if is_task(item):
            error = task_error(item)
            if error:
                where = "/".join([*path, str(item.get("name") or "без имени")])
                report.append(f"Задача «{where}» пропущена: {error}")
            else:
                out.append(item)
        elif is_category(item):
            name, children = next(iter(item.items()))
            out.append({name: drop_invalid(children, report, (*path, str(name)))})
    return out


def write_file_data(db: "Database", raw: Any, report: list[str] | None = None) -> int:
    """Заменить задачи деревом формата файла (None - задач нет); вернуть число задач.

    Задачи с ошибкой формата пропускаются, неизвестные поля отбрасываются (предупреждения -
    в report), недостающие и повторяющиеся iid назначаются. Внутри внешней транзакции
    запись идёт в ней.
    """
    from core.commands.store import assign_task_iids, count_tasks

    sink: list[str] = []
    cleaner = TaskCleaner(strict=False)
    tree = cleaner.tree(drop_invalid(raw, sink)) if raw is not None else []
    assign_task_iids(tree)
    if report is not None:
        report.extend(sink + cleaner.warnings())
    with db.transaction() as conn:
        write_tree(conn, tree)
    return count_tasks(tree)
