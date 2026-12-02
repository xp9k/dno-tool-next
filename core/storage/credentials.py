"""Учётные данные (логин и секрет) в таблицах базы.

Записи - таблица `credentials` с областью `scope` (hosts - хосты, cameras - камеры),
запись по умолчанию области - `credential_defaults`. Секрет хранится через core.secrets
(назначение CREDENTIAL_SECRET); API отдаёт только `has_secret` и `secret_length` (окно
маскирует секрет точками по длине). При записи отсутствующий секрет или «********»
оставляет прежний, пустая строка очищает.

Удаление записи база доводит сама: ссылки хостов и камер очищаются (ON DELETE SET NULL),
запись по умолчанию снимается (CASCADE). Камеры читаются из базы при каждом обращении,
хостам нужна правка дерева в памяти. Хранилище хостов узнаёт об этом через drop_credentials под
своей блокировкой записи, чтобы не вернуть очищенную ссылку следующей записью дерева.
"""

from __future__ import annotations

import contextlib
import logging
import threading
import uuid
from collections.abc import Callable
from typing import Any

from core import secrets
from core.errors import Invalid
from core.storage.db import Database
from core.storage.secret_fields import CREDENTIAL_SECRET

log = logging.getLogger(__name__)

SCOPES = ("hosts", "cameras")
SECRET_UNCHANGED = secrets.SECRET_MASK
_MAX_TEXT = 200
_MAX_SECRET = 1024

# Колбэк изменения: (область, подробности).
ChangeListener = Callable[[str, dict[str, Any]], None]


def check_scope(scope: Any) -> str:
    if scope not in SCOPES:
        raise Invalid(f"Неизвестная область учётных данных: {scope}")
    return scope


def _text(value: Any, name: str, limit: int = _MAX_TEXT) -> str:
    if value is None:
        return ""
    if not isinstance(value, str) or len(value) > limit or "\0" in value:
        raise Invalid(f"{name}: ожидается строка до {limit} символов")
    return value


class CredentialStore:
    def __init__(self, db: Database, on_change: ChangeListener | None = None, hosts: Any = None) -> None:
        self._db = db
        self._on_change = on_change
        # Хранилище хостов: write_lock() и drop_credentials(iids) (см. описание модуля).
        self._hosts = hosts
        self._lock = threading.RLock()

    @property
    def database(self) -> Database:
        return self._db

    def attach_hosts(self, hosts: Any) -> None:
        self._hosts = hosts

    # --- Чтение ------------------------------------------------------------------------

    def items(self, scope: str) -> list[dict[str, str]]:
        """Записи области по порядку: iid, name, login, secret (защищённый, как хранится)."""
        check_scope(scope)
        rows = self._db.query(
            "SELECT iid, name, login, secret FROM credentials WHERE scope=? ORDER BY position, rowid", (scope,))
        return [{"iid": iid, "name": name, "login": login, "secret": secret} for iid, name, login, secret in rows]

    def default_iid(self, scope: str) -> str:
        check_scope(scope)
        rows = self._db.query("SELECT credential_iid FROM credential_defaults WHERE scope=?", (scope,))
        return rows[0][0] if rows else ""

    def known(self, scope: str = "hosts") -> set[str]:
        check_scope(scope)
        return {row[0] for row in self._db.query("SELECT iid FROM credentials WHERE scope=?", (scope,))}

    def exists(self, iid: str, scope: str = "hosts") -> bool:
        check_scope(scope)
        return bool(self._db.query("SELECT 1 FROM credentials WHERE iid=? AND scope=?", (iid, scope)))

    def public(self, scope: str = "hosts") -> dict[str, Any]:
        """Вид для API: без секретов, с признаком и длиной секрета."""
        items = []
        for item in self.items(scope):
            view = secrets.public_view(item["secret"], CREDENTIAL_SECRET, self._db.box)
            items.append({"iid": item["iid"], "name": item["name"], "login": item["login"],
                          "has_secret": view["has_password"], "secret_length": view["password_length"]})
        return {"scope": scope, "default_iid": self.default_iid(scope), "items": items}

    def resolve(self, iid: str | None, scope: str = "hosts") -> tuple[str | None, str | None]:
        """Логин и открытый секрет: своя запись, иначе запись по умолчанию, иначе (None, None)."""
        check_scope(scope)
        row = None
        if iid:
            rows = self._db.query("SELECT login, secret FROM credentials WHERE iid=? AND scope=?", (iid, scope))
            row = rows[0] if rows else None
        if row is None:
            rows = self._db.query(
                "SELECT c.login, c.secret FROM credential_defaults d JOIN credentials c ON c.iid=d.credential_iid "
                "WHERE d.scope=?", (scope,))
            row = rows[0] if rows else None
        if row is None:
            return None, None
        login, stored = row
        secret = secrets.reveal_or_empty(stored, CREDENTIAL_SECRET, self._db.box) if stored else ""
        return (login or None, secret or None)

    def secrets(self, scope: str = "hosts") -> dict[str, tuple[str, str]]:
        """Логин и открытый секрет каждой записи (только для операций ядра, не для API)."""
        return {item["iid"]: (item["login"],
                              secrets.reveal_or_empty(item["secret"], CREDENTIAL_SECRET, self._db.box)
                              if item["secret"] else "")
                for item in self.items(scope)}

    def export(self, scope: str) -> dict[str, Any]:
        """Область целиком с секретами как хранятся (архив, копирование, возврат мастера)."""
        return {"default_iid": self.default_iid(scope), "items": self.items(scope)}

    def signature(self, scope: str = "hosts") -> tuple:
        """Признак содержимого области для ключей кэшей (меняется при любой правке)."""
        return (self.default_iid(scope), tuple(tuple(item.values()) for item in self.items(scope)))

    # --- Запись ------------------------------------------------------------------------

    def replace(self, scope: str, items: list[dict[str, Any]] | None, default_iid: str | None) -> dict[str, Any]:
        """Заменить набор области (items, None - не менять) и/или запись по умолчанию.

        Запись API: {iid?, name, login, secret?}; без iid - новая запись. Пустая
        default_iid снимает запись по умолчанию.
        """
        check_scope(scope)
        with self._lock:
            old = {item["iid"]: item for item in self.items(scope)}
            prepared: list[dict[str, str]] | None = None
            if items is not None:
                if not isinstance(items, list):
                    raise Invalid("items: ожидается список")
                prepared = []
                seen: set[str] = set()
                for item in items:
                    if not isinstance(item, dict):
                        raise Invalid("Учётные данные должны быть объектом")
                    iid = _text(item.get("iid"), "iid", 64) or uuid.uuid4().hex
                    if iid in seen:
                        raise Invalid(f"Учётные данные {iid} повторяются")
                    seen.add(iid)
                    stored = secrets.merge_secret(item.get("secret"), old.get(iid, {}).get("secret", ""),
                                                  CREDENTIAL_SECRET, max_len=_MAX_SECRET, box=self._db.box)
                    prepared.append({"iid": iid, "name": _text(item.get("name"), "name").strip(),
                                     "login": _text(item.get("login"), "login").strip(), "secret": stored})
            if default_iid is not None:
                default_iid = _text(default_iid, "default_iid", 64)
            self._write(scope, prepared, default_iid)
        return self.public(scope)

    def import_raw(self, scope: str, data: Any) -> None:
        """Заменить область данными формата export (секреты уже под ключом хранилища)."""
        check_scope(scope)
        data = data if isinstance(data, dict) else {}
        raw_items = data.get("items") if isinstance(data.get("items"), list) else []
        prepared: list[dict[str, str]] = []
        seen: set[str] = set()
        for item in raw_items:
            if not isinstance(item, dict):
                continue
            iid = str(item.get("iid") or "") or uuid.uuid4().hex
            if iid in seen:
                continue
            seen.add(iid)
            prepared.append({key: str(item.get(key) or "") for key in ("name", "login", "secret")} | {"iid": iid})
        default = str(data.get("default_iid") or "")
        if default not in seen:
            default = ""
        with self._lock:
            self._write(scope, prepared, default)

    def _write(self, scope: str, items: list[dict[str, str]] | None, default_iid: str | None) -> None:
        """Одна транзакция: набор области, запись по умолчанию; ссылки хостов - через drop_credentials."""
        guard = self._hosts.write_lock() if self._hosts is not None else contextlib.nullcontext()
        removed: set[str] = set()
        with guard:
            with self._db.transaction() as conn:
                if items is not None:
                    current = {row[0]: row[1] for row in conn.execute(
                        "SELECT iid, scope FROM credentials WHERE iid IN (%s)" % ",".join("?" * len(items)),
                        [item["iid"] for item in items])} if items else {}
                    for iid, other in current.items():
                        if other != scope:
                            raise Invalid(f"Учётные данные {iid} принадлежат другой области")
                    keep = {item["iid"] for item in items}
                    removed = {row[0] for row in conn.execute(
                        "SELECT iid FROM credentials WHERE scope=?", (scope,))} - keep
                    conn.executemany("DELETE FROM credentials WHERE iid=?", [(iid,) for iid in removed])
                    for position, item in enumerate(items):
                        conn.execute(
                            "INSERT INTO credentials(iid, scope, position, name, login, secret) VALUES(?, ?, ?, ?, ?, ?) "
                            "ON CONFLICT(iid) DO UPDATE SET position=excluded.position, name=excluded.name, "
                            "login=excluded.login, secret=excluded.secret",
                            (item["iid"], scope, position, item["name"], item["login"], item["secret"]),
                        )
                if default_iid is not None:
                    if default_iid:
                        if conn.execute("SELECT 1 FROM credentials WHERE iid=? AND scope=?",
                                        (default_iid, scope)).fetchone() is None:
                            raise Invalid("Учётные данные по умолчанию не найдены")
                        conn.execute(
                            "INSERT INTO credential_defaults(scope, credential_iid) VALUES(?, ?) "
                            "ON CONFLICT(scope) DO UPDATE SET credential_iid=excluded.credential_iid",
                            (scope, default_iid),
                        )
                    else:
                        conn.execute("DELETE FROM credential_defaults WHERE scope=?", (scope,))
            if removed and self._hosts is not None:
                self._hosts.drop_credentials(removed)
        if self._on_change is not None:
            try:
                self._on_change(scope, {"scope": scope})
            except Exception:  # noqa: BLE001 - подписчик не отменяет сохранённое
                log.exception("Ошибка обработчика изменения учётных данных")
