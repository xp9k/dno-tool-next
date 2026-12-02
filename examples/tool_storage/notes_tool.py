"""Пример инструмента ядра: «Журнал хостов» (данные инструмента в базе ядра).

Показывает все способы хранения, которые ядро даёт инструменту (руководство - docs/TOOLS.md):

- параметры инструмента - пары ключ-значение пространства `notes` (`storage.get/set`);
- секрет (токен внешней системы) - `storage.set_secret/get_secret`, в базе он защищён;
- короткая заметка у каждого хоста - данные по хостам `storage.hosts` (удаляются вместе с хостом,
  программа читает и пишет их сама через `ToolData`, свои маршруты не нужны);
- записи журнала - своя таблица `t_notes_entries` со ссылкой на хост (`{host_ref}`), схема
  ведётся шагами `define_tables`, выборка соединяется с таблицей `hosts`;
- объём: предел записей на хост (`keep_per_host`) и срок хранения (`keep_days`), старые записи
  удаляются короткими порциями (`purge`): блокировка записи у базы одна на ядро и все инструменты;
- удаление всех данных инструмента (`reset` -> `storage.drop(MIGRATIONS)`, маршрут `DELETE /notes`);
- подписка на изменения своего пространства (кэш параметров), перечитывание после импорта и
  схема заново после удаления данных мимо службы (`DELETE /storage/tools/notes`).

Подключение настоящего инструмента (этот пример ядро не подключает):

    # core/runtime.py, CoreRuntime.__init__ после self.storage = StorageHub(...)
    self.notes = NotesTool(self.storage)
    # core/api/app.py, create_app рядом с register_storage_routes(...)
    register_notes_routes(app, runtime.notes, auth)
"""

from __future__ import annotations

import threading
import time
from typing import Any

from fastapi import FastAPI
from pydantic import BaseModel, Field

from core.errors import Invalid, NotFound
from core.storage.tooldata import StorageChange, StorageHub
from protocol import API_PREFIX

NAMESPACE = "notes"
DEFAULTS = {"keep_per_host": 100, "keep_days": 0}
# Очистка по сроку: строк за одну транзакцию и наименьший промежуток между очистками при записи.
PURGE_BATCH = 500
PURGE_INTERVAL = 3600.0


def _move_legacy_entries(conn: Any, storage: Any) -> None:
    """Шаг 3: записи, которые ранняя версия держала списком в ключе `legacy`, - в таблицу.

    Шаг-функция идёт в транзакции миграции: методы storage работают внутри неё, а в SQL через
    conn имена раскрывает storage.expand. Хосты, которых уже нет, пропускаются.
    """
    legacy = storage.get("legacy") or []
    known = {row[0] for row in storage.query("SELECT iid FROM hosts")}
    rows = [(item["iid"], item["at"], item.get("author", ""), item["text"])
            for item in legacy if item.get("iid") in known]
    if rows:
        conn.executemany(storage.expand("INSERT INTO {t:entries}(iid, at, author, text) VALUES (?, ?, ?, ?)"), rows)
    storage.delete("legacy")


# Схема таблиц инструмента: шаги только дописываются в конец, выпущенные не меняются.
MIGRATIONS = [
    # 1: журнал хоста; {host_ref} - TEXT NOT NULL REFERENCES hosts(iid) ON DELETE CASCADE.
    """
    CREATE TABLE {t:entries} (
        id INTEGER PRIMARY KEY,
        iid {host_ref},
        at REAL NOT NULL,
        text TEXT NOT NULL
    );
    CREATE INDEX {t:entries_iid} ON {t:entries}(iid, at);
    """,
    # 2: новый столбец - новым шагом.
    "ALTER TABLE {t:entries} ADD COLUMN author TEXT NOT NULL DEFAULT ''",
    # 3: перенос данных - функцией.
    _move_legacy_entries,
    # 4: индекс для очистки по сроку (iid в начале индекса шага 1 ей не помогает).
    "CREATE INDEX {t:entries_at} ON {t:entries}(at)",
]


class NotesTool:
    """Служба инструмента: одна на runtime (у пользователя службы - его база)."""

    def __init__(self, hub: StorageHub) -> None:
        self.storage = hub.tool(NAMESPACE)
        self.storage.define_tables(MIGRATIONS)
        self._lock = threading.Lock()
        self._settings: dict[str, Any] | None = None
        self._purged_at = 0.0
        # Параметры кэшируются до изменения: правка из программы (PATCH /storage/tools/notes),
        # из другого маршрута или импорт архива сбрасывает кэш.
        self._unsubscribe = hub.subscribe(NAMESPACE, self._changed)

    def close(self) -> None:
        self._unsubscribe()

    def _changed(self, change: StorageChange) -> None:
        if change.reloaded or "settings" in change.keys:
            with self._lock:
                self._settings = None
        if change.reloaded:
            # Данные заменены импортом или удалены (DELETE /storage/tools/notes): схема нужна снова.
            # При целой схеме это одно чтение версии.
            self.storage.define_tables(MIGRATIONS)

    # --- Параметры и секрет --------------------------------------------------------

    def settings(self) -> dict[str, Any]:
        with self._lock:
            if self._settings is None:
                stored = self.storage.get("settings") or {}
                self._settings = {**DEFAULTS, **{k: v for k, v in stored.items() if k in DEFAULTS}}
            return dict(self._settings)

    def set_settings(self, values: dict[str, Any]) -> dict[str, Any]:
        unknown = set(values) - set(DEFAULTS)
        if unknown:
            raise Invalid(f"Поле {sorted(unknown)[0]} не поддерживается")
        current = self.settings()
        keep = values.get("keep_per_host", current["keep_per_host"])
        if not isinstance(keep, int) or isinstance(keep, bool) or not 1 <= keep <= 10000:
            raise Invalid("keep_per_host: целое от 1 до 10000")
        days = values.get("keep_days", current["keep_days"])
        if not isinstance(days, int) or isinstance(days, bool) or not 0 <= days <= 3650:
            raise Invalid("keep_days: целое от 0 (без срока) до 3650")
        self.storage.set("settings", {**self.settings(), **values})
        return self.settings()

    def set_token(self, token: str) -> None:
        self.storage.set_secret("token", token)

    def token(self) -> str:
        """Открытый токен - только внутри ядра; API отдаёт {"$secret": true|false}."""
        return self.storage.get_secret("token")

    # --- Журнал ---------------------------------------------------------------------

    def add(self, iid: str, text: str, author: str = "") -> dict[str, Any]:
        text = text.strip()
        if not text:
            raise Invalid("Пустая запись")
        if "@" in iid:
            raise NotFound("Журнал ведётся только для хостов этого ядра")
        keep = self.settings()["keep_per_host"]
        now = time.time()
        # Запись и обрезка - одна транзакция и одно событие storage.changed {tables: true}.
        with self.storage.transaction():
            if not self.storage.query("SELECT 1 FROM hosts WHERE iid=?", (iid,)):
                raise NotFound(f"Хост {iid} не найден")
            self.storage.execute("INSERT INTO {t:entries}(iid, at, author, text) VALUES (?, ?, ?, ?)",
                                 (iid, now, author, text))
            self.storage.execute(
                "DELETE FROM {t:entries} WHERE iid=? AND id NOT IN "
                "(SELECT id FROM {t:entries} WHERE iid=? ORDER BY at DESC, id DESC LIMIT ?)",
                (iid, iid, keep),
            )
            self.storage.hosts.set(iid, "last_at", now)
        # Очистка по сроку - после записи и вне её транзакции. В настоящем инструменте с частыми
        # записями её делает таймер (поток core.context.CtxThread), а не каждый вызов.
        if now - self._purged_at >= PURGE_INTERVAL:
            self.purge(now)
        return {"iid": iid, "at": now, "author": author, "text": text}

    def purge(self, now: float | None = None) -> int:
        """Удалить записи старше `keep_days`; вернуть их число (0 - срока нет).

        Порциями по PURGE_BATCH строк, каждая своей короткой транзакцией: запись в базу у ядра и
        всех инструментов идёт по очереди, и один долгий DELETE задержал бы их всех.
        """
        now = time.time() if now is None else now
        self._purged_at = now
        days = self.settings()["keep_days"]
        if not days:
            return 0
        border = now - days * 86400
        total = 0
        # Каждая порция - своя транзакция и своё событие storage.changed {tables}; пустой
        # очистке событие не нужно, поэтому сначала проверка (по индексу шага 4).
        while self.storage.query("SELECT 1 FROM {t:entries} WHERE at < ? LIMIT 1", (border,)):
            total += self.storage.execute(
                "DELETE FROM {t:entries} WHERE id IN (SELECT id FROM {t:entries} WHERE at < ? LIMIT ?)",
                (border, PURGE_BATCH),
            )
        return total

    def reset(self) -> bool:
        """Удалить все данные инструмента (параметры, токен, заметки хостов, журнал).

        Схема создаётся заново в той же транзакции: запись из другого потока не застанет
        инструмент без таблицы. Кэш параметров сбросит подписка (событие с `reloaded`).
        """
        return self.storage.drop(MIGRATIONS)

    def entries(self, iid: str | None = None, limit: int = 50) -> list[dict[str, Any]]:
        """Последние записи (всех хостов или одного) с именем хоста из дерева."""
        sql = ("SELECT e.id, e.iid, h.name, e.at, e.author, e.text FROM {t:entries} e "
               "JOIN hosts h ON h.iid = e.iid")
        params: tuple = ()
        if iid is not None:
            sql += " WHERE e.iid = ?"
            params = (iid,)
        sql += " ORDER BY e.at DESC, e.id DESC LIMIT ?"
        rows = self.storage.query(sql, params + (max(1, min(int(limit), 1000)),))
        return [{"id": row[0], "iid": row[1], "host": row[2], "at": row[3], "author": row[4], "text": row[5]}
                for row in rows]

    def remove(self, entry_id: int) -> bool:
        return self.storage.execute("DELETE FROM {t:entries} WHERE id=?", (entry_id,)) > 0


# --- Маршруты API ---------------------------------------------------------------------
# Модели запросов настоящего инструмента - в protocol/models.py (контракт), маршруты - в
# docs/API.md, клиентская сторона - client/src/protocol/.


class NoteEntryCreate(BaseModel):
    text: str = Field(min_length=1, max_length=4000)
    author: str = Field(default="", max_length=200)


def register_notes_routes(app: FastAPI, tool: NotesTool, auth: list) -> None:
    """Маршруты журнала: синхронные (`def`), ошибки - подклассы CoreError."""

    @app.get(f"{API_PREFIX}/notes/entries", dependencies=auth)
    def notes_entries(iid: str | None = None, limit: int = 50) -> dict:
        return {"entries": tool.entries(iid, limit)}

    @app.post(f"{API_PREFIX}/notes/entries/{{iid}}", status_code=201, dependencies=auth)
    def notes_add(iid: str, body: NoteEntryCreate) -> dict:
        return {"entry": tool.add(iid, body.text, body.author)}

    @app.delete(f"{API_PREFIX}/notes/entries/{{entry_id}}", dependencies=auth)
    def notes_remove(entry_id: int) -> dict:
        if not tool.remove(entry_id):
            raise NotFound(f"Нет записи {entry_id}")
        return {"deleted": True}

    @app.delete(f"{API_PREFIX}/notes", dependencies=auth)
    def notes_reset() -> dict:
        return {"deleted": tool.reset()}

    @app.get(f"{API_PREFIX}/notes/settings", dependencies=auth)
    def notes_settings() -> dict:
        return tool.settings()

    @app.patch(f"{API_PREFIX}/notes/settings", dependencies=auth)
    def notes_settings_update(body: dict) -> dict:
        return tool.set_settings(body)
