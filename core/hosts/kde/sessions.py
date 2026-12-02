"""Сеансы окон «Настройки KDE»: редактор на окно, действия запросами, состояние событиями.

События (у всех `client_id` и `session_id`): `kde.state` {state} - полный вид после
каждой смены, `kde.error` {code, message}, `kde.preview` (резервная копия для
восстановления), `kde.conflict` (сравнение с файлом хоста), `kde.saved`. Сеансы
клиента закрываются вместе с его потоком событий.
"""

from __future__ import annotations

import base64
import threading
import uuid
from typing import Any, Callable

from core.commands.device import Device
from core.errors import Busy, Invalid, NotFound
from core.hosts.kde.domain import KdeKey
from core.hosts.kde.editor import KdeEditor
from core.hosts.kde.service import KdeConnection


class _Session:
    def __init__(self, session_id: str, client_id: str, editor: KdeEditor) -> None:
        self.session_id = session_id
        self.client_id = client_id
        self.editor = editor


class KdeSessionService:
    def __init__(self, publish: Callable[[str, dict], Any], hosts: Callable[[str], dict]) -> None:
        self._publish = publish
        self._hosts = hosts
        self._lock = threading.Lock()
        self._sessions: dict[str, _Session] = {}

    def open(self, client_id: str, iid: str) -> dict[str, Any]:
        try:
            host = self._hosts(iid)
        except Exception:  # noqa: BLE001 - хоста нет в списке
            raise NotFound("Хост не найден") from None
        device = Device.from_host(host)
        session_id = uuid.uuid4().hex

        def publish_state(state: dict[str, Any]) -> None:
            self._publish("kde.state", {"client_id": client_id, "session_id": session_id, "state": state})

        def event(kind: str, data: dict[str, Any]) -> None:
            self._publish(kind, {"client_id": client_id, "session_id": session_id, **data})

        connection = KdeConnection(("local", device.iid), device.host, device.port, device.credential_iid,
                                   device.use_sudo)
        editor = KdeEditor(connection, publish_state, event)
        session = _Session(session_id, client_id, editor)
        with self._lock:
            self._sessions[session_id] = session
        return {"session_id": session_id, "state": editor.state()}

    def _session(self, session_id: str, client_id: str | None) -> _Session:
        with self._lock:
            session = self._sessions.get(session_id)
        if session is None or (client_id and session.client_id != client_id):
            raise NotFound("Сеанс настроек KDE не найден")
        return session

    def close(self, session_id: str, client_id: str | None = None) -> bool:
        with self._lock:
            session = self._sessions.get(session_id)
            if session is None or (client_id and session.client_id != client_id):
                return False
            self._sessions.pop(session_id, None)
        session.editor.close()
        return True

    def close_client(self, client_id: str) -> None:
        with self._lock:
            sessions = [s for s in self._sessions.values() if s.client_id == client_id]
        for session in sessions:
            self.close(session.session_id)

    def stop(self) -> None:
        with self._lock:
            sessions = list(self._sessions.values())
            self._sessions.clear()
        for session in sessions:
            session.editor.close()

    def state(self, session_id: str, client_id: str | None = None) -> dict[str, Any]:
        return self._session(session_id, client_id).editor.state()

    def action(self, session_id: str, client_id: str | None, action: str, body: dict[str, Any]) -> dict[str, Any]:
        """Действие окна; итог операций хоста придёт событиями."""
        editor = self._session(session_id, client_id).editor
        try:
            if action == "discover":
                started = editor.discover()
            elif action == "clear":
                editor.clear_profile()
                started = True
            elif action == "load":
                started = editor.load(str(body.get("username") or ""), int(body.get("uid") or 0),
                                      str(body.get("filename") or "kdeglobals"))
            elif action == "set":
                value = body.get("value")
                if value is not None and not isinstance(value, str):
                    raise Invalid("Значение - строка или null")
                editor.set_value(KdeKey(str(body.get("group") or ""), str(body.get("name") or "")), value)
                started = True
            elif action == "discard":
                editor.discard()
                started = True
            elif action == "save":
                started, error = editor.save()
                if error:
                    return {"started": False, "error": error}
            elif action == "backups":
                started = editor.list_backups()
            elif action == "preview":
                started = editor.preview_backup(str(body.get("backup_id") or ""))
            elif action == "restore":
                started = editor.restore(str(body.get("backup_id") or ""))
            elif action == "compare":
                started = editor.compare_remote()
            elif action == "resolve":
                keep = body.get("keep_local") or []
                editor.resolve_conflict([item for item in keep if isinstance(item, dict)])
                started = True
            elif action == "cancel":
                editor.cancel()
                started = True
            elif action == "export":
                return {"raw": base64.b64encode(editor.export_raw(bool(body.get("draft")))).decode("ascii")}
            else:
                raise Invalid("Неизвестное действие")
        except ValueError as error:
            raise Invalid(str(error)) from None
        if not started and action in ("discover", "load", "backups", "preview", "restore", "compare"):
            raise Busy("Операция уже выполняется или недоступна")
        # Синхронные правки возвращают состояние: клиент применяет его по порядку запросов.
        return {"started": bool(started), "state": editor.state()}
