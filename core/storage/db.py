"""База данных ядра: один файл SQLite на место хранения.

Данные:
- параметры - не в базе, а в файле `config.conf` рядом с ней (core/storage/configfile.py: раздел INI
  на раздел настроек); читают и пишут их методы `read_settings`/`write_settings` ниже;
- записи - таблицы с типизированными столбцами и внешними ключами: учётные данные
  (`credentials`, `credential_defaults`, core/storage/credentials.py), дерево хостов
  (`host_folders` и `hosts`, core/storage/host_tables.py), дерево задач (`task_folders`,
  `tasks`, `task_steps`, `task_params`, `task_ansible_links`, core/commands/task_tables.py),
  пользовательские панели (`toolbar_panels`, `toolbar_buttons`, core/storage/toolbar.py),
  камеры (`cameras`, core/cameras/tables.py), записи нод (`nodes`, core/nodes/tables.py),
  пользователи веба (`web_users`, core/web/tables.py), списки окон (`pinger_hosts`,
  `scanner_ports`, `topology_names`, core/storage/lists.py), ключи SSH ядра системных данных
  (`ssh_keys`, core/storage/key_store.py), агенты хостов (`agents`, `agent_interfaces`,
  core/agents/tables.py);
- пары ключ-значение инструментов (`kv`), данные инструментов по хостам (`host_data`,
  удаляются вместе с хостом) и таблицы, которые инструменты создают сами через версии схем
  (core/storage/tooldata.py).

Запись идёт в транзакции `BEGIN IMMEDIATE`: писатели по очереди, читатели не ждут (WAL).
Вложенная транзакция - точка сохранения: её ошибка откатывает только её.

Повреждённая или нечитаемая база не перезаписывается: ядро работает с пустой базой в
памяти, а любая запись получает StorageError с причиной, чтобы человек её увидел. База,
схема которой новее программы, открывается только для чтения.
"""

from __future__ import annotations

import json
import logging
import sqlite3
import threading
import time
import weakref
from collections.abc import Callable, Iterator
from contextlib import contextmanager
from pathlib import Path
from typing import Any

from core.errors import StorageError

log = logging.getLogger(__name__)

Migration = str | Callable[[sqlite3.Connection], None]

# Отметка файла базы программы (PRAGMA application_id): "DNO1".
APPLICATION_ID = 0x444E4F31


_BASE_SQL = """
    CREATE TABLE IF NOT EXISTS kv (
        namespace TEXT NOT NULL,
        key TEXT NOT NULL,
        value TEXT NOT NULL,
        updated_at REAL NOT NULL,
        PRIMARY KEY (namespace, key)
    );
    CREATE TABLE IF NOT EXISTS meta (
        key TEXT PRIMARY KEY,
        value TEXT NOT NULL
    );
    CREATE TABLE IF NOT EXISTS credentials (
        iid TEXT PRIMARY KEY,
        scope TEXT NOT NULL CHECK (scope IN ('hosts', 'cameras')),
        position INTEGER NOT NULL,
        name TEXT NOT NULL DEFAULT '',
        login TEXT NOT NULL DEFAULT '',
        secret TEXT NOT NULL DEFAULT '',
        UNIQUE (iid, scope)
    );
    CREATE INDEX IF NOT EXISTS credentials_scope ON credentials(scope, position);
    CREATE TABLE IF NOT EXISTS credential_defaults (
        scope TEXT PRIMARY KEY,
        credential_iid TEXT NOT NULL,
        FOREIGN KEY (credential_iid, scope) REFERENCES credentials(iid, scope) ON DELETE CASCADE
    );
"""

def _create_core_tables(conn: sqlite3.Connection) -> None:
    """Шаг 1 схемы ядра: все таблицы."""
    from core.agents import tables as agent_tables
    from core.cameras import tables as camera_tables
    from core.commands import task_tables
    from core.nodes import tables as node_tables
    from core.storage import host_tables, key_store, lists, toolbar
    from core.storage.tooldata import create_host_data_table
    from core.web import tables as web_tables

    for statement in _split_sql(_BASE_SQL):
        conn.execute(statement)
    host_tables.create_tables(conn)
    task_tables.create_tables(conn)
    toolbar.create_tables(conn)
    camera_tables.create_tables(conn)
    node_tables.create_tables(conn)
    web_tables.create_tables(conn)
    lists.create_tables(conn)
    key_store.create_tables(conn)
    create_host_data_table(conn)
    agent_tables.create_tables(conn)


# Схема самой базы. До первого релиза правится шаг 1, после него - только новые шаги в конце.
_CORE_SCHEMA: list[Migration] = [
    _create_core_tables,
]


def _dumps(value: Any) -> str:
    return json.dumps(value, ensure_ascii=False, separators=(",", ":"))


class Database:
    """Подключение к файлу базы; потокобезопасно (соединение на поток).

    version - версия программы: пишется в служебные отметки `created_by` и `last_opened_by`.
    """

    def __init__(self, path: Path | str, *, version: str = "", identity: Any = None, box: Any = None) -> None:
        self.path = Path(path) if str(path) != ":memory:" else None
        # Ящик секретов этой базы (SecretBox): хранилища защищают и раскрывают секреты им, а не общим
        # ящиком процесса, поэтому несколько баз с разными ключами в одном процессе не путаются.
        self._box = box
        # Чьими правами открываются файлы базы и config.conf: пользователь сеанса (SessionUser) или,
        # без него, процесс (root службы). Поток, который работает внутри `as_user`, иначе открыл
        # бы соединение с правами пользователя: файл `data.db` системного каталога ему закрыт,
        # а файлы пользовательской базы получили бы владельца root.
        self.identity = identity
        # Параметры (разделы настроек) - файл config.conf рядом с базой; для базы в памяти - память.
        from core.storage.configfile import FILE_NAME, ConfigFile

        self.config = ConfigFile(self.path.parent / FILE_NAME if self.path is not None else None, fs=self._fs)
        # Причина, по которой база недоступна для записи (None - всё в порядке).
        self.error: str | None = None
        # Файл открыт только для чтения (схема новее программы).
        self.read_only = False
        self._local = threading.local()
        self._connections: "weakref.WeakSet[_Conn]" = weakref.WeakSet()
        self._conn_lock = threading.Lock()
        # Повторно входимые: `ToolStorage.drop` держит блокировку и внутри вызывает ensure_schema.
        self._schema_locks: dict[str, threading.RLock] = {}
        self._memory_uri: str | None = None
        self._memory_keeper: sqlite3.Connection | None = None
        self._closed = False
        try:
            if self.path is not None:
                with self._fs():
                    self.path.parent.mkdir(parents=True, exist_ok=True)
            conn = self._conn()
            conn.execute("PRAGMA quick_check").fetchone()
            app_id = conn.execute("PRAGMA application_id").fetchone()[0]
            if app_id not in (0, APPLICATION_ID):
                raise sqlite3.DatabaseError(f"файл принадлежит другой программе (application_id {app_id:#x})")
            self.ensure_schema("core", _CORE_SCHEMA)
            self._complete_core_tables()
            if app_id != APPLICATION_ID:
                conn.execute(f"PRAGMA application_id={APPLICATION_ID}")
            if version:
                try:
                    self._mark_version(version)
                except StorageError as exc:
                    log.warning("Не удалось записать версию программы в базу: %s", exc.message)
        except StorageError as exc:
            # Схема новее программы: данные читаются, запись запрещена.
            self.error = f"База данных {self.path}: {exc.message}. Изменения не сохраняются"
            log.error(self.error)
            self._switch_to_read_only()
        except (sqlite3.DatabaseError, OSError) as exc:
            self.error = f"База данных {self.path} недоступна: {exc}. Изменения не сохраняются"
            log.error(self.error)
            self._switch_to_memory()

    def _complete_core_tables(self) -> None:
        """До первого релиза шаг 1 правится на месте: база, где он уже применён, получает новые таблицы.

        Все операторы шага - CREATE ... IF NOT EXISTS, повтор ничего не меняет в существующих таблицах.
        """
        if self.read_only:
            return
        with self._schema_lock("core"), self._transaction() as conn:
            _create_core_tables(conn)

    def _mark_version(self, version: str) -> None:
        with self.transaction() as conn:
            conn.execute("INSERT OR IGNORE INTO meta(key, value) VALUES('created_by', ?)", (_dumps(version),))
            conn.execute(
                "INSERT INTO meta(key, value) VALUES('last_opened_by', ?) "
                "ON CONFLICT(key) DO UPDATE SET value=excluded.value WHERE value != excluded.value",
                (_dumps(version),),
            )

    # --- Соединения ------------------------------------------------------------

    def _switch_to_read_only(self) -> None:
        """Тот же файл только для чтения; не открылся - пустая база в памяти."""
        self._drop_connections()
        self._local = threading.local()
        self.read_only = True
        try:
            self._conn().execute("SELECT count(*) FROM sqlite_master").fetchone()
        except sqlite3.DatabaseError as exc:
            log.error("База данных не открывается для чтения: %s", exc)
            self.read_only = False
            self._switch_to_memory()

    def _switch_to_memory(self) -> None:
        """Пустая база в памяти вместо повреждённого файла: чтение работает, запись - нет."""
        self._drop_connections()
        self._memory_uri = f"file:dno-broken-{id(self)}?mode=memory&cache=shared"
        self._memory_keeper = sqlite3.connect(self._memory_uri, uri=True, check_same_thread=False)
        self._local = threading.local()
        try:
            self.ensure_schema("core", _CORE_SCHEMA, force=True)
        except sqlite3.DatabaseError:
            log.exception("Не удалось создать базу в памяти")

    @property
    def box(self):
        """Ящик секретов базы; без своего - ящик текущего runtime (общий ящик процесса)."""
        if self._box is not None:
            return self._box
        from core import secrets

        return secrets.store_box()

    def _fs(self):
        """Контекст файловых операций базы: права `identity`, а не потока, который пришёл первым."""
        from core import session_user

        return session_user.as_identity(self.identity)

    def _open(self) -> sqlite3.Connection:
        with self._fs():
            return self._open_file()

    def _open_file(self) -> sqlite3.Connection:
        # check_same_thread=False: соединение по-прежнему служит одному потоку, но close()
        # должен закрыть все соединения из потока остановки, иначе файл остаётся занятым.
        options = {"isolation_level": None, "timeout": 30, "check_same_thread": False}
        if self._memory_uri is not None:
            conn = sqlite3.connect(self._memory_uri, uri=True, **options)
        elif self.read_only and self.path is not None:
            conn = sqlite3.connect(f"{self.path.resolve().as_uri()}?mode=ro", uri=True, **options)
        else:
            conn = sqlite3.connect(str(self.path) if self.path else ":memory:", **options)
            conn.execute("PRAGMA journal_mode=WAL")
            conn.execute("PRAGMA synchronous=NORMAL")
        conn.execute("PRAGMA busy_timeout=5000")
        conn.execute("PRAGMA foreign_keys=ON")
        return conn

    def _conn(self) -> sqlite3.Connection:
        if self._closed:
            raise StorageError("База данных закрыта")
        holder = getattr(self._local, "conn", None)
        if holder is None:
            holder = _Conn(self._open())
            self._local.conn = holder
            self._local.depth = 0
            with self._conn_lock:
                self._connections.add(holder)
        return holder.conn

    def _drop_connections(self) -> None:
        with self._conn_lock:
            for holder in list(self._connections):
                holder.close()
            self._connections = weakref.WeakSet()

    def close(self) -> None:
        if self._closed:
            return
        if not self.error and self.path is not None:
            # Статистика для планировщика запросов и пустой журнал WAL у закрытой базы.
            try:
                with self._fs():
                    conn = self._conn()
                    conn.execute("PRAGMA optimize")
                    conn.execute("PRAGMA wal_checkpoint(TRUNCATE)")
            except (sqlite3.DatabaseError, StorageError):
                pass
        self._closed = True
        with self._fs():
            # Последнее закрытое соединение удаляет -wal и -shm: от имени владельца каталога.
            self._drop_connections()
        if self._memory_keeper is not None:
            self._memory_keeper.close()
            self._memory_keeper = None

    # --- Транзакции -----------------------------------------------------------

    def _check_writable(self) -> None:
        if self.error:
            raise StorageError(self.error)

    @contextmanager
    def transaction(self) -> Iterator[sqlite3.Connection]:
        """Транзакция записи; вложенный вызов в том же потоке - точка сохранения внешней.

        Ошибка внутри вложенного блока откатывает только его изменения, даже если
        вызывающий её поймал и внешняя транзакция фиксируется.
        """
        self._check_writable()
        with self._transaction() as conn:
            yield conn

    @contextmanager
    def _transaction(self) -> Iterator[sqlite3.Connection]:
        conn = self._conn()
        depth = getattr(self._local, "depth", 0)
        if depth:
            savepoint = f"dno_sp_{depth}"
            try:
                conn.execute(f"SAVEPOINT {savepoint}")
            except sqlite3.DatabaseError as exc:
                raise StorageError(f"База данных недоступна: {exc}") from exc
            self._local.depth = depth + 1
            try:
                yield conn
            except BaseException:
                self._local.depth = depth
                try:
                    conn.execute(f"ROLLBACK TO {savepoint}")
                    conn.execute(f"RELEASE {savepoint}")
                except sqlite3.DatabaseError:
                    pass
                raise
            self._local.depth = depth
            try:
                conn.execute(f"RELEASE {savepoint}")
            except sqlite3.DatabaseError as exc:
                raise StorageError(f"Не удалось сохранить в базу: {exc}") from exc
            return
        try:
            conn.execute("BEGIN IMMEDIATE")
        except sqlite3.DatabaseError as exc:
            raise StorageError(f"База данных занята или недоступна: {exc}") from exc
        self._local.depth = 1
        try:
            yield conn
        except BaseException:
            self._local.depth = 0
            try:
                conn.execute("ROLLBACK")
            except sqlite3.DatabaseError:
                pass
            raise
        self._local.depth = 0
        try:
            conn.execute("COMMIT")
        except sqlite3.DatabaseError as exc:
            try:
                conn.execute("ROLLBACK")
            except sqlite3.DatabaseError:
                pass
            raise StorageError(f"Не удалось сохранить в базу: {exc}") from exc

    def query(self, sql: str, params: Any = ()) -> list[tuple]:
        """Чтение (вне транзакции записи - свой снимок WAL)."""
        try:
            return self._conn().execute(sql, params).fetchall()
        except sqlite3.DatabaseError as exc:
            raise StorageError(f"Ошибка чтения базы: {exc}") from exc

    # --- Версии схем ------------------------------------------------------------

    def ensure_schema(self, owner: str, migrations: list[Migration], *, force: bool = False) -> int:
        """Довести схему владельца до последней версии; вернуть версию.

        Версия - число применённых шагов списка. Шаг - SQL (несколько операторов) или
        функция от соединения. Все недостающие шаги идут в одной транзакции (внутри
        внешней транзакции - в точке сохранения); версия перечитывается после захвата
        блокировки записи, поэтому одновременный вызов из другого потока или процесса
        шаги не повторит.
        """
        known = len(migrations)
        with self._schema_lock(owner):
            version = self._read_version(owner)
            self._check_version(owner, version, known)
            if version == known:
                return version
            if not force:
                self._check_writable()
            with self._transaction() as conn:
                conn.execute("CREATE TABLE IF NOT EXISTS schema (owner TEXT PRIMARY KEY, version INTEGER NOT NULL)")
                row = conn.execute("SELECT version FROM schema WHERE owner=?", (owner,)).fetchone()
                version = row[0] if row else 0
                self._check_version(owner, version, known)
                for number, step in enumerate(migrations[version:], start=version + 1):
                    try:
                        if callable(step):
                            step(conn)
                        else:
                            for statement in _split_sql(step):
                                conn.execute(statement)
                    except sqlite3.DatabaseError as exc:
                        raise StorageError(f"Схема «{owner}», шаг {number}: {exc}") from exc
                conn.execute(
                    "INSERT INTO schema(owner, version) VALUES(?, ?) "
                    "ON CONFLICT(owner) DO UPDATE SET version=excluded.version",
                    (owner, known),
                )
            return known

    def _schema_lock(self, owner: str) -> threading.RLock:
        with self._conn_lock:
            return self._schema_locks.setdefault(owner, threading.RLock())

    def _read_version(self, owner: str) -> int:
        try:
            row = self._conn().execute("SELECT version FROM schema WHERE owner=?", (owner,)).fetchone()
        except sqlite3.OperationalError:
            return 0  # таблицы схем ещё нет
        return row[0] if row else 0

    @staticmethod
    def _check_version(owner: str, version: int, known: int) -> None:
        if version > known:
            raise StorageError(
                f"Схема «{owner}» в базе новее программы (версия {version}, известно {known}): обновите программу"
            )

    def schema_version(self, owner: str) -> int:
        rows = self.query("SELECT version FROM schema WHERE owner=?", (owner,))
        return rows[0][0] if rows else 0

    def schema_versions(self) -> dict[str, int]:
        """Версии схем всех владельцев (ядро и инструменты)."""
        return {owner: version for owner, version in self.query("SELECT owner, version FROM schema ORDER BY owner")}

    # --- Параметры (файл config.conf) -------------------------------------------------

    def read_settings(self) -> dict[str, Any]:
        """Разделы настроек: раздел -> значение (порядок - порядок файла)."""
        return self.config.read()

    def write_settings(self, changes: dict[str, Any], deleted: list[str] | tuple[str, ...] = ()) -> None:
        """Записать и удалить разделы настроек одним заменяющим файл действием.

        Повреждённая база или база новее программы настройки тоже не перезаписывают.
        """
        self._check_writable()
        self.config.write(changes, deleted)

    # --- Служебные отметки -----------------------------------------------------------

    def meta(self, key: str, default: Any = None) -> Any:
        rows = self.query("SELECT value FROM meta WHERE key=?", (key,))
        if not rows:
            return default
        try:
            return json.loads(rows[0][0])
        except ValueError:
            return default

    def set_meta(self, key: str, value: Any) -> None:
        with self.transaction() as conn:
            conn.execute(
                "INSERT INTO meta(key, value) VALUES(?, ?) ON CONFLICT(key) DO UPDATE SET value=excluded.value",
                (key, _dumps(value)),
            )

    # --- Копирование -----------------------------------------------------------------

    def backup_to(self, target: Path) -> None:
        """Целая копия базы в файл (резервная копия, перенос между хранилищами)."""
        target.parent.mkdir(parents=True, exist_ok=True)
        dest = sqlite3.connect(str(target))
        try:
            self._conn().backup(dest)
        finally:
            dest.close()


class _Conn:
    """Соединение потока; WeakSet хранит обёртки, чтобы закрыть всё при остановке."""

    __slots__ = ("conn", "__weakref__")

    def __init__(self, conn: sqlite3.Connection) -> None:
        self.conn = conn

    def close(self) -> None:
        try:
            self.conn.close()
        except sqlite3.Error:
            pass


def _split_sql(script: str) -> list[str]:
    """Операторы скрипта по одному (execute не принимает несколько, executescript делает COMMIT)."""
    statements: list[str] = []
    buffer = ""
    for line in script.splitlines(keepends=True):
        buffer += line
        if sqlite3.complete_statement(buffer):
            if buffer.strip():
                statements.append(buffer.strip())
            buffer = ""
    if buffer.strip():
        statements.append(buffer.strip())
    return statements
