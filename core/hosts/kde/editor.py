"""Редактор настроек KDE в ядре: адресный снимок, черновик правок и операции на хосте.

Одно окно - один сеанс редактора (`KdeEditor`). Операции (список пользователей,
чтение файла, сохранение, резервные копии, сравнение с хостом) идут по одной в
фоновом потоке; после каждой смены состояния редактор отдаёт полный вид
(`state()`), окно только показывает его. Ответы хоста проверяются по контексту
запроса так же, как раньше в окне.
"""

from __future__ import annotations

import base64
import difflib
import threading
from core.context import CtxThread
from pathlib import PurePosixPath
from typing import Any, Callable

from core.hosts.kde.labels import group_title
from core.hosts.kde.domain import KdeDraft, KdeKey, KdeProfile, KdeSnapshot
from core.hosts.kde.schema import KDE_FILES, KdeSetting, editable_setting, setting_for, settings_for_snapshot
from core.hosts.kde.service import KdeConnection, KdeOperationControl, KdeOperationError, KdeService


def format_value(definition: KdeSetting, value: str | None) -> str:
    """Значение для таблицы: варианты выбора и признаки по-человечески."""
    if value is None:
        return "Не задано (наследовать)"
    if definition.kind == "restriction" and value.lower() in ("true", "false"):
        return "Запретить" if value.lower() == "false" else "Разрешить"
    if definition.kind == "bool" and value.lower() in ("true", "false"):
        return "Да" if value.lower() == "true" else "Нет"
    if definition.kind == "enum":
        return next((title for title, stored in definition.choices if stored == value), value)
    return value


def unified_diff(before: bytes, after: bytes, left: str, right: str) -> str:
    return "".join(difflib.unified_diff(
        before.decode("utf-8-sig", "replace").splitlines(keepends=True),
        after.decode("utf-8-sig", "replace").splitlines(keepends=True),
        left, right,
    ))


def _key(data: dict[str, Any]) -> KdeKey:
    return KdeKey(str(data.get("group") or ""), str(data.get("name") or ""))


class KdeEditor:
    """Состояние одного окна; publish вызывается после каждой смены состояния."""

    def __init__(self, connection: KdeConnection, publish: Callable[[dict[str, Any]], None],
                 event: Callable[[str, dict[str, Any]], None]) -> None:
        self.connection = connection
        self.service = KdeService()
        self._publish_state = publish
        self._event = event
        self.profiles: tuple[KdeProfile, ...] = ()
        self.draft: KdeDraft | None = None
        self.invalid: dict[KdeKey, tuple[str | None, str]] = {}
        self.backups: list[dict[str, Any]] = []
        self.ssh_username = ""
        self.version = ""
        self.message = "Подключение ещё не выполнено."
        self.error_code = ""
        self.ready = False
        self.error_details = ""
        self.catalog_filename = "kdeglobals"
        self._control: KdeOperationControl | None = None
        self._thread: threading.Thread | None = None
        self._operation = ""
        self._requested: dict[str, Any] = {}
        self._closing = False
        self._pending_remote: KdeSnapshot | None = None
        self._lock = threading.RLock()
        self._revision = 0
        self._seen_snapshot: KdeSnapshot | None = None
        self._snapshot_seq = 0

    # --- Состояние -----------------------------------------------------------------

    @property
    def busy(self) -> bool:
        return self._control is not None

    @property
    def dirty(self) -> bool:
        return bool(self.invalid or (self.draft and self.draft.dirty))

    def value(self, key: KdeKey) -> str | None:
        if key in self.invalid:
            return self.invalid[key][0]
        return self.draft.value(key) if self.draft else None

    def _definitions(self) -> dict[KdeKey, KdeSetting]:
        if self.draft is None:
            return {}
        snapshot = self.draft.snapshot
        filename = PurePosixPath(snapshot.target.path).name
        settings: dict[KdeKey, KdeSetting] = {d.key: d for d in settings_for_snapshot(snapshot)}
        for key in snapshot.document.entries:
            settings.setdefault(key, setting_for(filename, key))
        for _source, document in snapshot.source_documents:
            for key in document.entries:
                settings.setdefault(key, setting_for(filename, key))
        return settings

    def _rows(self, settings: dict[KdeKey, KdeSetting]) -> list[dict[str, Any]]:
        if self.draft is None:
            return []
        snapshot = self.draft.snapshot
        rows = sorted(settings.values(), key=lambda d: (d.category, d.key.group.casefold(), d.title.casefold(), d.key.name))
        result = []
        writable = snapshot.document.writable
        for definition in rows:
            key = definition.key
            local = self.value(key)
            effective, source, locked = snapshot.policy(key)
            entry = snapshot.document.entries.get(key)
            editable = (definition.editable and writable and not locked and (entry is None or entry.editable)
                        and editable_setting(snapshot, key) is not None)
            result.append({
                "group": key.group, "group_title": group_title(key.group), "name": key.name, "label": key.label,
                "filename": definition.filename,
                "title": definition.title, "description": definition.description, "category": definition.category,
                "kind": definition.kind, "resource": definition.resource, "support": definition.support,
                "apply_hint": definition.apply_hint, "choices": [list(choice) for choice in definition.choices],
                "evidence": definition.source, "editable": editable,
                "local": local, "local_display": format_value(definition, local),
                "original": entry.value if entry else None,
                "changed": key in self.draft.changes, "invalid": self.invalid.get(key, (None, ""))[1],
                "effective": effective, "effective_display": format_value(definition, effective),
                "policy_source": source, "locked": locked,
                "entry_flags_readonly": bool(entry and not entry.editable),
            })
        return result

    def _snapshot_view(self, settings: dict[KdeKey, KdeSetting]) -> dict[str, Any] | None:
        if self.draft is None:
            return None
        snapshot = self.draft.snapshot
        try:
            rendered = self.draft.render()
            render_error = ""
        except ValueError as error:
            rendered, render_error = snapshot.raw, str(error)
        changes = []
        for key, value in sorted(self.draft.changes.items()):
            entry = snapshot.document.entries.get(key)
            before = entry.value if entry else None
            definition = settings.get(key)
            changes.append({
                "group": key.group, "name": key.name, "label": key.label, "before": before, "after": value,
                "title": definition.title if definition else key.name,
                "before_display": (format_value(definition, before) if definition
                                   else before if before is not None else "Не задано"),
                "after_display": (format_value(definition, value) if definition
                                  else value if value is not None else "Удалить локальную запись"),
                "apply_hint": definition.apply_hint if definition else "Не определено",
            })
        return {
            "username": snapshot.target.profile.username, "uid": snapshot.target.profile.uid,
            "home": snapshot.target.profile.home, "sessions": list(snapshot.target.profile.sessions),
            "path": snapshot.target.path, "filename": PurePosixPath(snapshot.target.path).name,
            "exists": snapshot.exists, "fingerprint": snapshot.fingerprint,
            "writable": snapshot.document.writable, "issues": list(snapshot.document.issues),
            "environment_note": snapshot.environment_note, "loaded_at": snapshot.loaded_at,
            "version": snapshot.version, "resources": {k: list(v) for k, v in snapshot.resources.items()},
            "sources": [{"path": item.path, "error": item.error, "fingerprint": item.fingerprint}
                        for item in snapshot.sources],
            "raw": snapshot.raw.decode("utf-8-sig", "replace"),
            "draft_raw": rendered.decode("utf-8-sig", "replace"), "render_error": render_error,
            "diff": unified_diff(snapshot.raw, rendered, "Исходный снимок", "Черновик"),
            "changes": changes,
        }

    def state(self) -> dict[str, Any]:
        with self._lock:
            self._revision += 1
            snapshot = self.draft.snapshot if self.draft else None
            if snapshot is not self._seen_snapshot:
                # Номер снимка меняется с каждым новым прочитанным файлом (окно перестраивает поля).
                self._seen_snapshot = snapshot
                self._snapshot_seq += 1
            settings = self._definitions()
            return {
                "snapshot_seq": self._snapshot_seq,
                "invalid": [{"group": key.group, "name": key.name, "label": key.label, "error": error}
                            for key, (_value, error) in self.invalid.items()],
                "revision": self._revision, "busy": self.busy, "dirty": self.dirty, "ready": self.ready, "operation": self._operation,
                "message": self.message, "error_code": self.error_code, "error_details": self.error_details,
                "profiles": [{"username": p.username, "uid": p.uid, "gid": p.gid, "home": p.home,
                              "sessions": list(p.sessions)} for p in self.profiles],
                "ssh_username": self.ssh_username, "version": self.version,
                "catalog_filename": self.catalog_filename, "files": [[k, v] for k, v in KDE_FILES.items()],
                "backups": list(self.backups), "snapshot": self._snapshot_view(settings),
                "rows": self._rows(settings),
            }

    def _changed(self) -> None:
        self._publish_state(self.state())

    # --- Действия окна -----------------------------------------------------------------

    def discover(self) -> bool:
        return self._start("discover", {"operation": "discover"})

    def clear_profile(self) -> None:
        with self._lock:
            if self.busy:
                return
            self.draft = None
            self.invalid.clear()
            self.backups.clear()
            self.ready = False
            self.error_code = ""
            self.error_details = ""
            self.message = "Выберите пользователя."
        self._changed()

    def load(self, username: str, uid: int, filename: str = "kdeglobals") -> bool:
        if filename not in KDE_FILES:
            raise ValueError("Неизвестный файл настроек KDE")
        self.catalog_filename = filename
        return self._start("load", {"operation": "load", "username": username, "uid": int(uid), "filename": filename})

    def set_value(self, key: KdeKey, value: str | None) -> None:
        with self._lock:
            if not self.ready or self.busy or self.draft is None:
                raise ValueError("Дождитесь загрузки выбранного профиля.")
            definition = editable_setting(self.draft.snapshot, key)
            if definition is None:
                raise ValueError("Семантика параметра не подтверждена; доступен только просмотр.")
            try:
                entry = self.draft.snapshot.document.entries.get(key)
                if value != (entry.value if entry else None):
                    definition.validate(value)
                self.draft.set(key, value)
            except ValueError as error:
                self.invalid[key] = (value, str(error))
            else:
                self.invalid.pop(key, None)
        self._changed()

    def discard(self) -> None:
        with self._lock:
            if self.draft and not self.busy:
                self.draft = KdeDraft(self.draft.snapshot)
                self.invalid.clear()
        self._changed()

    def save(self) -> tuple[bool, str]:
        with self._lock:
            if not self.ready or self.busy or self.draft is None or self.error_code == "unknown":
                return False, ""
            if self.invalid:
                return False, "Исправьте значения полей с ошибками перед сохранением."
            try:
                request = self.service.save_request(self.connection, self.draft)
            except (KdeOperationError, ValueError) as error:
                return False, str(error)
        return self._start("save", request), ""

    def list_backups(self) -> bool:
        if self.draft and self.ready:
            return self._start("backups", self.service.target_request(self.draft.snapshot, "backups"))
        return False

    def preview_backup(self, backup_id: str) -> bool:
        if self.draft and self.ready:
            request = self.service.target_request(self.draft.snapshot, "backup_content")
            request["backup_id"] = backup_id
            return self._start("backup_content", request)
        return False

    def restore(self, backup_id: str) -> bool:
        if not self.draft or not self.ready or self.dirty or self.error_code == "unknown":
            return False
        request = self.service.target_request(self.draft.snapshot, "restore")
        request.update({"backup_id": backup_id, "expected": self.draft.snapshot.fingerprint,
                        "policies": {item.path: item.fingerprint for item in self.draft.snapshot.sources}})
        return self._start("restore", request)

    def compare_remote(self) -> bool:
        if not self.draft or self.busy:
            return False
        return self._start("compare", self.service.target_request(self.draft.snapshot, "load"))

    def resolve_conflict(self, keep_local: list[dict[str, Any]]) -> None:
        with self._lock:
            remote = self._pending_remote
            self._pending_remote = None
            if self.draft is None or remote is None or remote.target.identity != self.connection.identity:
                return
            before = self.draft
            rebased, conflicts = before.rebase(remote)
            keep = {_key(item) for item in keep_local}
            for key in conflicts:
                if key in keep:
                    rebased.set(key, before.changes[key])
            self.draft = rebased
            self.invalid.clear()
            self.ready = True
            self.error_code = ""
            self.error_details = ""
            self.message = "Версии объединены в черновик. Проверьте изменения перед сохранением."
        self._changed()

    def cancel(self) -> None:
        control = self._control
        if control is not None:
            self.message = "Остановка операции…"
            control.cancel()
            self._changed()

    def close(self) -> None:
        self._closing = True
        control = self._control
        if control is not None:
            control.cancel()

    def export_raw(self, draft: bool) -> bytes:
        if not self.draft:
            raise ValueError("Профиль не прочитан")
        return self.draft.render() if draft else self.draft.snapshot.raw

    # --- Операции --------------------------------------------------------------------------

    def _start(self, operation: str, request: dict[str, Any]) -> bool:
        with self._lock:
            if self.busy or self._closing:
                return False
            self._operation = operation
            self._requested = dict(request)
            self.error_details = ""
            if operation == "load":
                self.ready = False
            self.error_code = ""
            self.message = "Начинаем операцию…"
            control = KdeOperationControl()
            self._control = control
            self._thread = CtxThread(target=self._run, args=(control, dict(request)), daemon=True,
                                            name=f"kde-{operation}")
        self._changed()
        self._thread.start()
        return True

    def _progress(self, control: KdeOperationControl, message: str) -> None:
        if control is self._control and not self._closing:
            self.message = message
            self._changed()

    def _run(self, control: KdeOperationControl, request: dict[str, Any]) -> None:
        data: dict[str, Any] | None = None
        code = message = details = ""
        try:
            data = self.service.request(self.connection, request, control, lambda text: self._progress(control, text))
        except KdeOperationError as error:
            code, message, details = error.code, str(error), error.details
        except Exception as error:  # noqa: BLE001 - граница рабочего потока
            code, message = "internal", f"Внутренняя ошибка операции: {type(error).__name__}."
        with self._lock:
            self._control = None
            if self._closing:
                return
            if data is None:
                self.error_code = code
                self.error_details = details
                self.message = message
                if code == "unknown":
                    self.ready = False
                self._event("kde.error", {"code": code, "message": message})
            else:
                try:
                    self._apply(data)
                except (ValueError, KeyError, TypeError, KdeOperationError) as error:
                    self.ready = False
                    self.error_code = error.code if isinstance(error, KdeOperationError) else "protocol"
                    self.message = str(error)
                    self._event("kde.error", {"code": "protocol", "message": "Не удалось проверить ответ хоста: " + str(error)})
        self._changed()

    def _apply(self, data: dict[str, Any]) -> None:
        operation = self._operation
        if operation == "discover":
            self.profiles = tuple(KdeProfile.from_dict(item) for item in data["profiles"])
            self.ssh_username = str(data.get("ssh_username", ""))
            self.version = str(data.get("version", "")).strip()
            self.message = f"Найдено пользователей: {len(self.profiles)}. Выберите профиль."
            return
        if operation == "backups":
            self.backups = list(data.get("backups", []))
            self.message = f"Резервных копий текущего файла: {len(self.backups)}."
            return
        if operation == "backup_content":
            raw = base64.b64decode(data["raw"], validate=True)
            snapshot = self.draft.snapshot if self.draft else None
            self._event("kde.preview", {
                "backup_id": str(self._requested["backup_id"]), "exists": bool(data["exists"]),
                "diff": unified_diff(snapshot.raw, raw, "Сейчас", "Выбранная копия") if snapshot else "",
                "host": snapshot.target.host if snapshot else "", "username": snapshot.target.profile.username if snapshot else "",
                "path": snapshot.target.path if snapshot else "",
            })
            return
        previous = self.draft.snapshot if self.draft else None
        snapshot = self.service.decode_snapshot(self.connection, data["snapshot"], previous if operation != "load" else None)
        if operation == "load" and (
            snapshot.target.profile.username != self._requested["username"]
            or snapshot.target.profile.uid != self._requested["uid"]
            or PurePosixPath(snapshot.target.path).name != self._requested["filename"]
        ):
            raise KdeOperationError("target", "Ответ не соответствует выбранному пользователю или файлу.")
        if operation == "compare":
            local = self.draft
            if local is None:
                return
            _rebased, conflicts = local.rebase(snapshot)
            self._pending_remote = snapshot
            self._event("kde.conflict", {
                "username": snapshot.target.profile.username, "path": snapshot.target.path,
                "original": local.snapshot.raw.decode("utf-8-sig", "replace"),
                "remote": snapshot.raw.decode("utf-8-sig", "replace"),
                "draft": local.render().decode("utf-8-sig", "replace"),
                "conflicts": [{"group": key.group, "name": key.name, "label": key.label,
                               "remote_locked": snapshot.policy(key)[2]} for key in conflicts],
            })
            return
        if operation == "save" and previous is not None and self.draft and snapshot.raw != self.draft.render():
            raise KdeOperationError("unknown", "Проверенный ответ не совпадает с отправленными изменениями.")
        self.draft = KdeDraft(snapshot)
        self.invalid.clear()
        self.backups = []
        self.ready = True
        self.version = snapshot.version or self.version
        if operation in ("save", "restore"):
            self.message = "Файл сохранён и проверен. Применение к приложениям может потребовать повторного входа."
            self._event("kde.saved", {})
        else:
            self.message = ("Файл прочитан." if snapshot.exists
                            else "Личного файла нет. Меняйте параметры - файл будет создан при сохранении.")
