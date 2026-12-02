"""Данные инструментов в базе ядра: один удобный способ для любого модуля.

Инструмент получает своё пространство имён: `runtime.storage.tool("pinger")`.

- Пары ключ-значение (значение - JSON): `get`, `set`, `update`, `delete`, `items`.
- Данные по хостам: `tool.hosts` (`HostData`) - те же пары, но у каждого хоста свои; удаляются
  вместе с хостом (внешний ключ на `hosts.iid`, каскад).
- Секреты: `set_secret` / `get_secret` (и у `tool.hosts`) через core.secrets. В базе секрет -
  `{"$secret": <защищённое значение>}`; `update` принимает `{"$secret": "<открытый текст>"}` и защищает
  его сам, `{"$secret": true}` оставляет прежний секрет. Экспорт и перенос понимают секреты сами.
- Свои таблицы: `define_tables(миграции)` создаёт таблицы с префиксом `t_<имя>_` и ведёт версию
  схемы. В SQL: `{t:имя}` - имя своей таблицы, `{host_ref}` - столбец-ссылка на хост
  (`TEXT NOT NULL REFERENCES hosts(iid) ON DELETE CASCADE`), например
  `CREATE TABLE {t:history} (iid {host_ref}, at REAL, ms REAL)`.
  `execute` меняет только свои таблицы, `query` только читает (свои таблицы, `hosts` и
  `host_folders` для JOIN); запрет держит sqlite3 authorizer, он же не пускает к транзакциям,
  триггерам, представлениям и временным объектам.
- `with tool.transaction():` - несколько изменений атомарно и одно событие в конце.
- `drop()` - удалить все данные инструмента (пары, данные по хостам, свои таблицы и версию их
  схемы); `drop(миграции)` сразу создаёт схему заново в той же транзакции.
- Изменения: событие `storage.changed {namespace, keys[, iids]}` клиентам и подписчики
  `subscribe(callback)` внутри ядра (получают StorageChange). Удаление хоста событий данных не
  шлёт: о нём сообщает `hosts.changed`. После импорта архива и переноса данных подписчики
  получают StorageChange с `reloaded=True` (кэш инструмента надо перечитать целиком).

Руководство для авторов инструментов и пример - docs/TOOLS.md, examples/tool_storage/.

Служебные имена (`settings`, `hosts`, `commands`, ...) инструментам недоступны.
"""

from __future__ import annotations

import json
import logging
import re
import sqlite3
import threading
import time
from collections.abc import Callable, Iterator
from contextlib import contextmanager
from dataclasses import dataclass, field
from typing import Any

from core import secrets
from core.errors import Invalid, NotFound, StorageError
from core.storage.db import Database, Migration
from core.storage.secret_fields import TOOL_SECRET_KEY, host_data_purpose, tool_purpose

log = logging.getLogger(__name__)

NAME_RE = re.compile(r"^[a-z][a-z0-9_]{1,31}$")
TABLE_RE = re.compile(r"^[a-z][a-z0-9_]{0,31}$")
KEY_MAX = 200
VALUE_MAX = 4 * 1024 * 1024
RESERVED = frozenset({"settings", "hosts", "commands", "core", "meta", "schema", "kv", "sqlite",
                      "storage", "secrets", "keys", "host_data", "host_folders", "credentials", "credential_defaults"})
# Таблицы ядра, которые инструменту можно читать (JOIN с хостами, проверка внешнего ключа).
READABLE_CORE_TABLES = frozenset({"hosts", "host_folders", "sqlite_master", "sqlite_schema"})
HOST_REF = "TEXT NOT NULL REFERENCES hosts(iid) ON DELETE CASCADE"

HOST_DATA_SQL = (
    """
    CREATE TABLE IF NOT EXISTS host_data (
        namespace TEXT NOT NULL,
        iid TEXT NOT NULL REFERENCES hosts(iid) ON DELETE CASCADE,
        key TEXT NOT NULL,
        value TEXT NOT NULL,
        updated_at REAL NOT NULL,
        PRIMARY KEY (namespace, iid, key)
    )
    """,
    "CREATE INDEX IF NOT EXISTS host_data_key ON host_data(namespace, key)",
    "CREATE INDEX IF NOT EXISTS host_data_iid ON host_data(iid)",
)

# Действия SQLite, которые инструменту не нужны никогда.
_DENIED = {
    sqlite3.SQLITE_PRAGMA, sqlite3.SQLITE_ATTACH, sqlite3.SQLITE_DETACH,
    sqlite3.SQLITE_TRANSACTION, sqlite3.SQLITE_SAVEPOINT,
    sqlite3.SQLITE_CREATE_TRIGGER, sqlite3.SQLITE_DROP_TRIGGER,
    sqlite3.SQLITE_CREATE_VIEW, sqlite3.SQLITE_DROP_VIEW,
    sqlite3.SQLITE_CREATE_TEMP_TABLE, sqlite3.SQLITE_CREATE_TEMP_INDEX, sqlite3.SQLITE_CREATE_TEMP_TRIGGER,
    sqlite3.SQLITE_CREATE_TEMP_VIEW, sqlite3.SQLITE_DROP_TEMP_TABLE, sqlite3.SQLITE_DROP_TEMP_INDEX,
    sqlite3.SQLITE_DROP_TEMP_TRIGGER, sqlite3.SQLITE_DROP_TEMP_VIEW,
    sqlite3.SQLITE_CREATE_VTABLE, sqlite3.SQLITE_DROP_VTABLE,
}
_WRITES = {sqlite3.SQLITE_INSERT, sqlite3.SQLITE_UPDATE, sqlite3.SQLITE_DELETE}
_SCHEMA_CHANGES = {sqlite3.SQLITE_CREATE_TABLE, sqlite3.SQLITE_DROP_TABLE, sqlite3.SQLITE_ALTER_TABLE,
                   sqlite3.SQLITE_CREATE_INDEX, sqlite3.SQLITE_DROP_INDEX}


def create_host_data_table(conn: sqlite3.Connection) -> None:
    """Шаг схемы ядра: таблица данных инструментов по хостам."""
    for statement in HOST_DATA_SQL:
        conn.execute(statement)


@dataclass(frozen=True)
class StorageChange:
    """Изменение данных инструмента: ключи, хосты (данные по хостам) и признак изменения таблиц."""

    namespace: str
    keys: list[str] = field(default_factory=list)
    iids: list[str] = field(default_factory=list)
    tables: bool = False
    # Данные базы заменены целиком (импорт архива, перенос): перечитать всё.
    reloaded: bool = False


Listener = Callable[[StorageChange], None]


def check_namespace(name: Any) -> str:
    if not isinstance(name, str) or not NAME_RE.match(name):
        raise Invalid("Имя пространства данных: латиница в нижнем регистре, цифры и _, 2..32 символа")
    if name in RESERVED:
        raise Invalid(f"Имя «{name}» занято ядром")
    return name


def check_key(key: Any) -> str:
    if not isinstance(key, str) or not key or len(key) > KEY_MAX or any(ord(ch) < 32 for ch in key):
        raise Invalid(f"Ключ: непустая строка до {KEY_MAX} символов без управляющих символов")
    return key


def check_iid(iid: Any) -> str:
    if not isinstance(iid, str) or not iid or len(iid) > KEY_MAX:
        raise Invalid("iid хоста: непустая строка")
    if "@" in iid:
        raise NotFound("Данные хранятся только для хостов этого ядра, не для хостов нод")
    return iid


def _dumps(value: Any) -> str:
    try:
        text = json.dumps(value, ensure_ascii=False, separators=(",", ":"), allow_nan=False)
    except (TypeError, ValueError) as exc:
        raise Invalid(f"Значение не сохраняется в JSON: {exc}") from None
    if len(text) > VALUE_MAX:
        raise Invalid("Значение больше 4 МиБ")
    return text


def _loads(raw: str, where: str) -> tuple[bool, Any]:
    try:
        return True, json.loads(raw)
    except ValueError:
        log.error("Данные «%s» повреждены", where)
        return False, None


def is_secret(value: Any) -> bool:
    return isinstance(value, dict) and set(value) == {TOOL_SECRET_KEY}


def public_value(value: Any) -> Any:
    """Значение для API: секрет не выдаётся, вместо него {"$secret": true} (есть) или false."""
    if is_secret(value):
        return {TOOL_SECRET_KEY: bool(value[TOOL_SECRET_KEY])}
    return value


def _prepare(value: Any, purpose: str, box: Any = None) -> tuple[bool, Any]:
    """(записывать ли, значение для базы) с учётом секретов: строка защищается, true - прежний."""
    if not is_secret(value):
        return True, value
    plain = value[TOOL_SECRET_KEY]
    if plain is True:
        return False, None  # прежний секрет остаётся
    if plain is False or plain == "":
        return True, {TOOL_SECRET_KEY: ""}
    if not isinstance(plain, str):
        raise Invalid("Секрет - строка")
    return True, {TOOL_SECRET_KEY: secrets.protect(plain, purpose, box)}


def _reveal(value: Any, purpose: str, default: str, box: Any = None) -> str:
    if not is_secret(value) or not value[TOOL_SECRET_KEY]:
        return default
    return secrets.reveal(value[TOOL_SECRET_KEY], purpose, box)


# Действующий authorizer соединений потока: стек на соединение. Вложенный блок (query внутри
# шага миграции) возвращает внешний запрет, а не снимает его; None в стеке - служебный SQL ядра.
_AUTH = threading.local()


@contextmanager
def _authorize(conn: sqlite3.Connection, check: Callable[..., int] | None) -> Iterator[sqlite3.Connection]:
    stacks = getattr(_AUTH, "stacks", None)
    if stacks is None:
        stacks = _AUTH.stacks = {}
    stack = stacks.setdefault(id(conn), [])
    stack.append(check)
    conn.set_authorizer(check)
    try:
        yield conn
    finally:
        stack.pop()
        if stack:
            conn.set_authorizer(stack[-1])
        else:
            del stacks[id(conn)]
            conn.set_authorizer(None)


class ToolStorage:
    """Пространство данных одного инструмента."""

    def __init__(self, db: Database, namespace: str, notify: Callable[[StorageChange], None]) -> None:
        self._db = db
        self.namespace = check_namespace(namespace)
        self._notify_hub = notify
        self._prefix = f"t_{namespace}_"
        self._batch = threading.local()
        self.hosts = HostData(self)

    # --- События и транзакции --------------------------------------------------------

    def _notify(self, keys: list[str] | None = None, iids: list[str] | None = None, tables: bool = False,
                reloaded: bool = False) -> None:
        batch = getattr(self._batch, "change", None)
        if batch is not None:
            batch[0].update(keys or ())
            batch[1].update(iids or ())
            batch[2][0] = batch[2][0] or tables
            batch[2][1] = batch[2][1] or reloaded
            return
        self._notify_hub(StorageChange(self.namespace, sorted(set(keys or ())), sorted(set(iids or ())), tables,
                                       reloaded))

    @contextmanager
    def _collect(self) -> Iterator[None]:
        """Копить изменения блока и сообщить о них одним событием после его успешного конца."""
        outer = getattr(self._batch, "change", None) is None
        if outer:
            self._batch.change = (set(), set(), [False, False])
        try:
            yield
        except BaseException:
            if outer:
                self._batch.change = None
            raise
        if outer:
            keys, iids, flags = self._batch.change
            self._batch.change = None
            if keys or iids or flags[0] or flags[1]:
                self._notify_hub(StorageChange(self.namespace, sorted(keys), sorted(iids), flags[0], flags[1]))

    @contextmanager
    def transaction(self) -> Iterator[None]:
        """Несколько изменений одной транзакцией; событие одно, после фиксации."""
        with self._collect(), self._core_transaction():
            yield

    # Служебный SQL ядра (kv, host_data, BEGIN/SAVEPOINT) идёт без запрета инструмента: его
    # методы можно вызывать и внутри шага миграции. Код инструмента в этот момент не выполняется.

    def _core_query(self, sql: str, params: Any = ()) -> list[tuple]:
        with _authorize(self._db._conn(), None):  # noqa: SLF001 - соединение потока
            return self._db.query(sql, params)

    @contextmanager
    def _core_transaction(self) -> Iterator[sqlite3.Connection]:
        with _authorize(self._db._conn(), None):  # noqa: SLF001
            with self._db.transaction() as conn:
                yield conn

    # --- Ключ-значение ------------------------------------------------------------

    def get(self, key: str, default: Any = None) -> Any:
        rows = self._core_query("SELECT value FROM kv WHERE namespace=? AND key=?", (self.namespace, check_key(key)))
        if not rows:
            return default
        ok, value = _loads(rows[0][0], f"{self.namespace}/{key}")
        return value if ok else default

    def items(self, prefix: str = "") -> dict[str, Any]:
        """Все пары пространства (ключи с префиксом prefix) в порядке ключей."""
        out: dict[str, Any] = {}
        for key, raw in self._core_query(
            "SELECT key, value FROM kv WHERE namespace=? AND substr(key, 1, ?)=? ORDER BY key",
            (self.namespace, len(prefix), prefix),
        ):
            ok, value = _loads(raw, f"{self.namespace}/{key}")
            if ok:
                out[key] = value
        return out

    def set(self, key: str, value: Any) -> None:
        self.update({key: value})

    def update(self, values: dict[str, Any], deleted: list[str] | tuple[str, ...] = ()) -> None:
        """Записать и удалить ключи одной транзакцией."""
        if not isinstance(values, dict):
            raise Invalid("Ожидается объект ключ -> значение")
        rows = []
        now = time.time()
        for key, value in values.items():
            write, stored = _prepare(value, tool_purpose(self.namespace, check_key(key)), self._db.box)
            if write:
                rows.append((self.namespace, key, _dumps(stored), now))
        removed = [check_key(key) for key in deleted]
        if not rows and not removed:
            return
        with self._core_transaction() as conn:
            conn.executemany(
                "INSERT INTO kv(namespace, key, value, updated_at) VALUES(?, ?, ?, ?) "
                "ON CONFLICT(namespace, key) DO UPDATE SET value=excluded.value, updated_at=excluded.updated_at",
                rows,
            )
            conn.executemany("DELETE FROM kv WHERE namespace=? AND key=?", [(self.namespace, key) for key in removed])
        self._notify([row[1] for row in rows] + removed)

    def delete(self, key: str) -> bool:
        existed = bool(self._core_query("SELECT 1 FROM kv WHERE namespace=? AND key=?", (self.namespace, check_key(key))))
        if existed:
            self.update({}, [key])
        return existed

    def clear(self) -> None:
        keys = list(self.items())
        if keys:
            self.update({}, keys)

    # --- Секреты ------------------------------------------------------------------

    def set_secret(self, key: str, value: str) -> None:
        """Сохранить секрет (пароль, токен): в базе он защищён core.secrets."""
        if not isinstance(value, str):
            raise Invalid("Секрет - строка")
        self.update({key: {TOOL_SECRET_KEY: value}})

    def get_secret(self, key: str, default: str = "") -> str:
        return _reveal(self.get(key), tool_purpose(self.namespace, key), default, self._db.box)

    # --- Свои таблицы -------------------------------------------------------------

    def table(self, name: str) -> str:
        """Полное имя таблицы инструмента: t_<пространство>_<name>."""
        if not TABLE_RE.match(name or ""):
            raise Invalid("Имя таблицы: латиница в нижнем регистре, цифры и _")
        return self._prefix + name

    def define_tables(self, migrations: list[Migration]) -> int:
        """Довести схему таблиц инструмента до последней версии; вернуть версию.

        В SQL шагов: {t:имя} - своя таблица, {host_ref} - ссылка на хост. Шаг-функция получает
        соединение и этот объект: `step(conn, storage)`; в SQL через conn имена раскрывает
        `storage.expand(sql)` или `storage.table(имя)`, методы storage (`execute`, `query`,
        `get`, `update`, `hosts.*`) работают внутри шага в той же транзакции. Шаги выполняются
        с тем же запретом чужих таблиц, что и `execute`; все недостающие шаги - одна транзакция,
        событие об изменениях в шагах - одно, после неё.
        """
        steps: list[Migration] = []
        for step in migrations:
            if callable(step):
                steps.append(lambda conn, step=step: self._guarded_call(conn, lambda: step(conn, self)))
            else:
                sql = self.expand(step)
                steps.append(lambda conn, sql=sql: self.run_schema_sql(conn, sql))
        with self._collect(), _authorize(self._db._conn(), None):  # noqa: SLF001 - BEGIN ядра
            return self._db.ensure_schema(f"tool:{self.namespace}", steps)

    def expand(self, sql: str) -> str:
        """Раскрыть {t:имя} и {host_ref}."""
        sql = sql.replace("{host_ref}", HOST_REF)
        return re.sub(r"\{t:([a-z][a-z0-9_]{0,31})\}", lambda m: self.table(m.group(1)), sql)

    def run_schema_sql(self, conn: sqlite3.Connection, sql: str) -> None:
        """Выполнить SQL схемы (несколько операторов) с запретом чужих таблиц."""
        from core.storage.db import _split_sql

        def run() -> None:
            for statement in _split_sql(sql):
                conn.execute(statement)

        self._guarded_call(conn, run)

    def _guarded_call(self, conn: sqlite3.Connection, func: Callable[[], Any]) -> Any:
        with _authorize(conn, self._authorizer(write=True)):
            try:
                return func()
            except sqlite3.DatabaseError as exc:
                raise StorageError(f"Данные «{self.namespace}»: {exc}") from exc

    def _own(self, name: str | None) -> bool:
        return bool(name) and name.startswith(self._prefix)

    def _authorizer(self, *, write: bool) -> Callable[..., int]:
        """Только таблицы инструмента; чтение ещё и hosts/host_folders. write=False - только чтение."""

        def check(action: int, arg1: str | None, arg2: str | None, _db: str | None, _trigger: str | None) -> int:
            if action in _DENIED:
                return sqlite3.SQLITE_DENY
            if action == sqlite3.SQLITE_READ:
                return sqlite3.SQLITE_OK if self._own(arg1) or arg1 in READABLE_CORE_TABLES else sqlite3.SQLITE_DENY
            if action in _WRITES:
                # Записи в sqlite_master - служебная часть CREATE/ALTER/DROP, они разрешены отдельно.
                if arg1 in ("sqlite_master", "sqlite_schema"):
                    return sqlite3.SQLITE_OK if write else sqlite3.SQLITE_DENY
                return sqlite3.SQLITE_OK if write and self._own(arg1) else sqlite3.SQLITE_DENY
            if action in _SCHEMA_CHANGES:
                if not write:
                    return sqlite3.SQLITE_DENY
                if action in (sqlite3.SQLITE_CREATE_INDEX, sqlite3.SQLITE_DROP_INDEX):
                    # arg1 - индекс, arg2 - таблица: оба свои, иначе индекс потеряется при экспорте.
                    return sqlite3.SQLITE_OK if self._own(arg1) and self._own(arg2) else sqlite3.SQLITE_DENY
                name = arg2 if action == sqlite3.SQLITE_ALTER_TABLE else arg1
                return sqlite3.SQLITE_OK if self._own(name) else sqlite3.SQLITE_DENY
            return sqlite3.SQLITE_OK

        return check

    def _guarded(self, conn: sqlite3.Connection, *, write: bool):
        return _authorize(conn, self._authorizer(write=write))

    def execute(self, sql: str, params: Any = (), *, many: bool = False, notify: bool = True) -> int:
        """Изменение своих таблиц ({t:имя} раскрывается); вернуть число изменённых строк."""
        sql = self.expand(sql)
        with self._core_transaction() as conn:
            with self._guarded(conn, write=True):
                try:
                    cursor = conn.executemany(sql, params) if many else conn.execute(sql, params)
                except sqlite3.DatabaseError as exc:
                    raise StorageError(f"Данные «{self.namespace}»: {exc}") from exc
                count = cursor.rowcount
        if notify:
            self._notify(tables=True)
        return count

    def query(self, sql: str, params: Any = ()) -> list[tuple]:
        """Чтение своих таблиц (и hosts, host_folders); изменения здесь запрещены."""
        sql = self.expand(sql)
        conn = self._db._conn()  # noqa: SLF001 - соединение потока
        with self._guarded(conn, write=False):
            try:
                return conn.execute(sql, params).fetchall()
            except sqlite3.DatabaseError as exc:
                raise StorageError(f"Данные «{self.namespace}»: {exc}") from exc

    def tables(self) -> list[str]:
        rows = self._core_query(
            "SELECT name FROM sqlite_master WHERE type='table' AND substr(name, 1, ?)=? ORDER BY name",
            (len(self._prefix), self._prefix),
        )
        return [row[0] for row in rows]

    # --- Удаление всех данных -----------------------------------------------------

    def drop(self, migrations: list[Migration] | None = None) -> bool:
        """Удалить все данные инструмента; вернуть, было ли что удалять.

        Уходят пары ключ-значение (и секреты), данные по хостам, свои таблицы с индексами и версия
        их схемы, одной транзакцией. migrations - сразу создать схему заново в той же транзакции
        (как `define_tables`): другой поток не застанет инструмент без таблиц. Без них схему
        создаст следующий `define_tables`. Событие одно, после фиксации: подписчикам
        StorageChange с `reloaded=True`, программам `storage.changed {reloaded: true}`.
        """
        owner = f"tool:{self.namespace}"
        # Порядок блокировок тот же, что у ensure_schema: версия схемы, затем запись в базу.
        with self._collect(), self._db._schema_lock(owner), self._core_transaction() as conn:  # noqa: SLF001
            # Свои таблицы могут ссылаться друг на друга: внешние ключи проверяются при фиксации,
            # когда удалены уже все таблицы.
            conn.execute("PRAGMA defer_foreign_keys=ON")
            removed = conn.execute("DELETE FROM kv WHERE namespace=?", (self.namespace,)).rowcount
            removed += conn.execute("DELETE FROM host_data WHERE namespace=?", (self.namespace,)).rowcount
            tables = [row[0] for row in conn.execute(
                "SELECT name FROM sqlite_master WHERE type='table' AND substr(name, 1, ?)=?",
                (len(self._prefix), self._prefix),
            )]
            for table in tables:
                conn.execute(f'DROP TABLE "{table}"')
            removed += conn.execute("DELETE FROM schema WHERE owner=?", (owner,)).rowcount
            existed = bool(removed or tables)
            if existed:
                self._notify(reloaded=True)
            if migrations is not None:
                self.define_tables(migrations)
        return existed


class HostData:
    """Данные инструмента по хостам: у каждого хоста свои пары ключ-значение.

    Записи хоста удаляются вместе с ним. Хост, которого нет в дереве (или хост ноды), - NotFound.
    """

    def __init__(self, tool: ToolStorage) -> None:
        self._tool = tool
        self._db = tool._db  # noqa: SLF001
        self.namespace = tool.namespace

    def get(self, iid: str, key: str, default: Any = None) -> Any:
        rows = self._tool._core_query("SELECT value FROM host_data WHERE namespace=? AND iid=? AND key=?",  # noqa: SLF001
                              (self.namespace, check_iid(iid), check_key(key)))
        if not rows:
            return default
        ok, value = _loads(rows[0][0], f"{self.namespace}/{iid}/{key}")
        return value if ok else default

    def items(self, iid: str, prefix: str = "") -> dict[str, Any]:
        """Пары хоста (ключи с префиксом prefix) в порядке ключей."""
        out: dict[str, Any] = {}
        for key, raw in self._tool._core_query(  # noqa: SLF001
            "SELECT key, value FROM host_data WHERE namespace=? AND iid=? AND substr(key, 1, ?)=? ORDER BY key",
            (self.namespace, check_iid(iid), len(prefix), prefix),
        ):
            ok, value = _loads(raw, f"{self.namespace}/{iid}/{key}")
            if ok:
                out[key] = value
        return out

    def all(self, key: str | None = None) -> dict[str, dict[str, Any]]:
        """Данные всех хостов: iid -> {ключ: значение}; key - только этот ключ."""
        sql = "SELECT iid, key, value FROM host_data WHERE namespace=?"
        params: tuple = (self.namespace,)
        if key is not None:
            sql += " AND key=?"
            params += (check_key(key),)
        out: dict[str, dict[str, Any]] = {}
        for iid, name, raw in self._tool._core_query(sql + " ORDER BY iid, key", params):  # noqa: SLF001
            ok, value = _loads(raw, f"{self.namespace}/{iid}/{name}")
            if ok:
                out.setdefault(iid, {})[name] = value
        return out

    def by_key(self, key: str) -> dict[str, Any]:
        """Значение ключа у всех хостов, где он есть: iid -> значение."""
        return {iid: values[key] for iid, values in self.all(key).items()}

    def hosts(self) -> list[str]:
        """iid хостов, у которых есть данные инструмента."""
        rows = self._tool._core_query("SELECT DISTINCT iid FROM host_data WHERE namespace=? ORDER BY iid",  # noqa: SLF001
                                      (self.namespace,))
        return [row[0] for row in rows]

    def set(self, iid: str, key: str, value: Any) -> None:
        self.update(iid, {key: value})

    def update(self, iid: str, values: dict[str, Any], deleted: list[str] | tuple[str, ...] = ()) -> None:
        """Записать и удалить ключи хоста одной транзакцией."""
        check_iid(iid)
        if not isinstance(values, dict):
            raise Invalid("Ожидается объект ключ -> значение")
        rows = []
        now = time.time()
        for key, value in values.items():
            write, stored = _prepare(value, host_data_purpose(self.namespace, iid, check_key(key)), self._db.box)
            if write:
                rows.append((self.namespace, iid, key, _dumps(stored), now))
        removed = [check_key(key) for key in deleted]
        if not rows and not removed:
            return
        with self._tool._core_transaction() as conn:  # noqa: SLF001
            if not conn.execute("SELECT 1 FROM hosts WHERE iid=?", (iid,)).fetchone():
                raise NotFound(f"Хост {iid} не найден")
            conn.executemany(
                "INSERT INTO host_data(namespace, iid, key, value, updated_at) VALUES(?, ?, ?, ?, ?) "
                "ON CONFLICT(namespace, iid, key) DO UPDATE SET value=excluded.value, updated_at=excluded.updated_at",
                rows,
            )
            conn.executemany("DELETE FROM host_data WHERE namespace=? AND iid=? AND key=?",
                             [(self.namespace, iid, key) for key in removed])
        self._tool._notify([row[2] for row in rows] + removed, [iid])  # noqa: SLF001

    def delete(self, iid: str, key: str) -> bool:
        existed = self.get(iid, key, _MISSING) is not _MISSING
        if existed:
            self.update(iid, {}, [key])
        return existed

    def clear(self, iid: str) -> bool:
        """Удалить все данные инструмента у хоста; вернуть, было ли что удалять."""
        keys = list(self.items(iid))
        if keys:
            self.update(iid, {}, keys)
        return bool(keys)

    def set_secret(self, iid: str, key: str, value: str) -> None:
        if not isinstance(value, str):
            raise Invalid("Секрет - строка")
        self.update(iid, {key: {TOOL_SECRET_KEY: value}})

    def get_secret(self, iid: str, key: str, default: str = "") -> str:
        return _reveal(self.get(iid, key), host_data_purpose(self.namespace, iid, key), default, self._db.box)


_MISSING = object()


class StorageHub:
    """Пространства данных инструментов одной базы и рассылка изменений."""

    def __init__(self, db: Database, publish: Callable[[str, dict], Any] | None = None) -> None:
        self._db = db
        self._publish = publish
        self._lock = threading.Lock()
        self._tools: dict[str, ToolStorage] = {}
        self._listeners: dict[str, list[Listener]] = {}

    def tool(self, namespace: str) -> ToolStorage:
        with self._lock:
            storage = self._tools.get(namespace)
            if storage is None:
                storage = ToolStorage(self._db, namespace, self._changed)
                self._tools[namespace] = storage
            return storage

    def subscribe(self, namespace: str, callback: Listener) -> Callable[[], None]:
        """Подписка на изменения пространства (callback(StorageChange)); вернуть отписку."""
        check_namespace(namespace)
        with self._lock:
            self._listeners.setdefault(namespace, []).append(callback)

        def cancel() -> None:
            with self._lock:
                items = self._listeners.get(namespace, [])
                if callback in items:
                    items.remove(callback)

        return cancel

    def reloaded(self) -> None:
        """Данные базы заменены (импорт архива, перенос): подписчики перечитывают всё своё."""
        with self._lock:
            listeners = {namespace: list(items) for namespace, items in self._listeners.items() if items}
        for namespace, callbacks in listeners.items():
            change = StorageChange(namespace, reloaded=True)
            for callback in callbacks:
                try:
                    callback(change)
                except Exception:  # noqa: BLE001 - подписчик не отменяет перечитывание остальных
                    log.exception("Ошибка подписчика данных «%s»", namespace)

    def namespaces(self) -> list[str]:
        names = {row[0] for row in self._db.query("SELECT DISTINCT namespace FROM kv")}
        names.update(row[0] for row in self._db.query("SELECT DISTINCT namespace FROM host_data"))
        for (name,) in self._db.query("SELECT owner FROM schema WHERE substr(owner, 1, 5)='tool:'"):
            names.add(name[5:])
        return sorted(names)

    def inspect(self) -> dict[str, Any]:
        """Сводка для диагностики: версии схем, пространства и объём их данных."""
        kv = dict(self._db.query("SELECT namespace, count(*) FROM kv GROUP BY namespace"))
        host_rows = {namespace: (rows, hosts) for namespace, rows, hosts in self._db.query(
            "SELECT namespace, count(*), count(DISTINCT iid) FROM host_data GROUP BY namespace")}
        versions = self._db.schema_versions()
        tools = []
        for namespace in self.namespaces():
            storage = self.tool(namespace)
            tables = {}
            for table in storage.tables():
                tables[table] = self._db.query(f'SELECT count(*) FROM "{table}"')[0][0]
            rows, hosts = host_rows.get(namespace, (0, 0))
            tools.append({"namespace": namespace, "keys": kv.get(namespace, 0), "host_rows": rows,
                          "hosts": hosts, "schema_version": versions.get(f"tool:{namespace}", 0), "tables": tables})
        counts = {name: self._db.query(f"SELECT count(*) FROM {name}")[0][0]
                  for name in ("kv", "credentials", "hosts", "host_folders", "host_data")}
        counts["settings"] = len(self._db.read_settings())  # разделы config.conf
        return {"schemas": versions, "counts": counts, "tools": tools, "read_only": self._db.read_only,
                "error": self._db.error or ""}

    def _changed(self, change: StorageChange) -> None:
        if self._publish is not None:
            data: dict[str, Any] = {"namespace": change.namespace, "keys": change.keys}
            if change.iids:
                data["iids"] = change.iids
            if change.tables:
                data["tables"] = True
            if change.reloaded:
                data["reloaded"] = True
            try:
                from protocol.models import EventType

                self._publish(EventType.STORAGE_CHANGED, data)
            except Exception:  # noqa: BLE001
                log.exception("Не удалось отправить storage.changed")
        with self._lock:
            listeners = list(self._listeners.get(change.namespace, []))
        for callback in listeners:
            try:
                callback(change)
            except Exception:  # noqa: BLE001 - подписчик не отменяет сохранённое
                log.exception("Ошибка подписчика данных «%s»", change.namespace)

    def require(self, namespace: str) -> ToolStorage:
        """Пространство для API: неверное или служебное имя - NotFound."""
        try:
            return self.tool(namespace)
        except Invalid as exc:
            raise NotFound(exc.message) from None
