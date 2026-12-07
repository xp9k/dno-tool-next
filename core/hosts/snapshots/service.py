"""Запуски инструмента «Снимки ФС» для окон.

Действия: `scan` (тома, снимки, пользователи), `create`, `delete`, `restore` (снимки томов),
`backup` (папки пользователей на компьютер оператора), `deploy` (архив папки в домашний каталог
пользователя хоста), `skel` (архив в /etc/skel). Хосты обрабатываются параллельно в пуле
размера `execution.thread_count` (очередь сверх лимита допустима).

Операция со снимками идёт на хосте временной службой systemd и не зависит от SSH: ядро
запускает её и раз в секунду читает файл хода. Обрыв связи - переподключение до
`RECONNECT_WINDOW` секунд. Восстановление с перезагрузкой: ядро ждёт возвращения хоста
(до `REBOOT_WINDOW`), по смене boot_id и отметке восстановления на хосте подтверждает итог.
Архивы папок передаются потоком по SSH (tar.gz), файлы на компьютере оператора создаются от
имени пользователя программы (`profiles.ArchiveWriter`).

События (у всех `client_id` и `run_id`):
- `snapshots.hosts` {items: [{iid, state, phase, percent, cancellable, error, warnings, scan?, saved?}]}
  - состояние хостов, порции не чаще раза в 50 мс; `scan` - ответ поиска, `saved` - пути архивов;
- `snapshots.log` {entries: [{iid, host, message}]} - строки журнала;
- `snapshots.finished` {aborted, ok, failed} - после последней порции.

Пользователи в системе: `restore` с `logout` перед восстановлением /home завершает сеансы
пользователей за компьютером (SSH не трогается), `deploy` с `logout` - сеансы этого пользователя;
`deploy` без `logout` и `force` у вошедшего пользователя - отказ хоста.

Отмена: поиск и передача архивов закрывают соединения; создание и удаление получают отмену на
хосте; восстановление после начала изменений не прерывается. Закрытие потока событий окна
прекращает наблюдение, операции со снимками на хостах продолжаются (их покажет следующий поиск).
"""

from __future__ import annotations

import base64
import json
import re
import threading
import time
import uuid
from concurrent.futures import Future
from dataclasses import dataclass, field
from typing import Any, Callable

from core.commands.device import Device
from core.context import CtxThread
from core.errors import Busy, Invalid, NotFound
from core.hosts.snapshots import profiles
from core.hosts.snapshots.remote import Aborted, ConnectSettings, HostConnection, RemoteError
from core.services.pools import TrackedThreadPoolExecutor

ACTIONS = ("scan", "create", "delete", "restore", "backup", "deploy", "skel")
STREAMING = ("scan", "backup", "deploy", "skel")
TARGETS = ("root", "home")
FLUSH_INTERVAL = 0.05
POLL_INTERVAL = 1.0
RECONNECT_WINDOW = 60.0
REBOOT_WINDOW = 600.0
REBOOT_POLL = 5.0
STALE_AFTER = 45.0
TERMINAL = ("done", "failed", "cancelled", "rebooting")
SNAPSHOT_RE = re.compile(r"^[0-9A-Za-z][0-9A-Za-z._-]{0,63}$")
USER_RE = re.compile(r"^[a-z_][a-z0-9_.-]{0,31}\$?$", re.IGNORECASE)
ACTION_LABELS = {
    "scan": "Поиск снимков",
    "create": "Создание снимка",
    "delete": "Удаление снимка",
    "restore": "Восстановление снимка",
    "backup": "Сохранение папок пользователей",
    "deploy": "Развёртывание папки пользователя",
    "skel": "Развёртывание в /etc/skel",
}


@dataclass
class _Host:
    iid: str
    device: Device
    targets: dict[str, str] = field(default_factory=dict)  # цель -> снимок (удаление, восстановление)
    users: list[str] = field(default_factory=list)          # сохранение папок: имена или ["*"]


@dataclass
class _Run:
    client_id: str
    run_id: str
    action: str
    hosts: list[_Host]
    options: dict[str, Any]
    owner: Any = None
    cancel: threading.Event = field(default_factory=threading.Event)    # мягкая отмена (окно)
    hard: threading.Event = field(default_factory=threading.Event)      # закрыть соединения
    detach: threading.Event = field(default_factory=threading.Event)    # перестать наблюдать
    lock: threading.Lock = field(default_factory=threading.Lock)
    pending: dict[str, dict[str, Any]] = field(default_factory=dict)
    logs: list[dict[str, str]] = field(default_factory=list)
    connections: set = field(default_factory=set)
    ok: int = 0
    failed: int = 0
    thread: threading.Thread | None = None
    pool: TrackedThreadPoolExecutor | None = None


def _encode(options: dict[str, Any]) -> str:
    return base64.b64encode(json.dumps(options, ensure_ascii=False).encode("utf-8")).decode("ascii")


def _size(value: int | float | None) -> str:
    size = float(value or 0)
    for unit in ("Б", "КБ", "МБ", "ГБ"):
        if size < 1024 or unit == "ГБ":
            return f"{size:.0f} {unit}" if unit == "Б" else f"{size:.1f} {unit}"
        size /= 1024
    return ""


class SnapshotService:
    def __init__(self, publish: Callable[[str, dict], Any], hosts: Callable[[str], dict],
                 settings: Callable[[], dict[str, Any]], threads: Callable[[], int]) -> None:
        self._publish = publish
        self._hosts = hosts
        self._settings = settings
        self._threads = threads
        self._lock = threading.Lock()
        self._runs: dict[str, _Run] = {}
        self._busy: dict[str, str] = {}

    # ------------------------------------------------------------------ запуск

    def start(self, client_id: str, run_id: str, action: str, items: list[Any],
              options: dict[str, Any] | None = None, owner: Any = None) -> dict[str, Any]:
        if not run_id or len(run_id) > 64 or not all(ch.isalnum() or ch == "-" for ch in run_id):
            raise Invalid("Неверный номер запуска")
        if action not in ACTIONS:
            raise Invalid(f"Неизвестное действие: {action}")
        options = self._options(action, options or {}, owner)
        hosts: list[_Host] = []
        seen: set[str] = set()
        for item in items:
            if not isinstance(item, dict) or not isinstance(item.get("iid"), str) or not item["iid"]:
                raise Invalid("Пункт запуска - объект с iid")
            iid = item["iid"]
            if iid in seen:
                continue
            seen.add(iid)
            try:
                device = Device.from_host(self._hosts(iid))
            except Exception:  # noqa: BLE001 - хоста нет в списке
                raise NotFound(f"Хост не найден: {iid}") from None
            host = _Host(iid, device)
            if action in ("delete", "restore"):
                for target in TARGETS:
                    value = item.get(target)
                    if value in (None, ""):
                        continue
                    if not isinstance(value, str) or not SNAPSHOT_RE.match(value):
                        raise Invalid(f"Неверный снимок у хоста {device.name or iid}")
                    host.targets[target] = value
                if not host.targets:
                    continue
            if action == "backup":
                users = item.get("users")
                if not isinstance(users, list) or any(not isinstance(u, str) for u in users):
                    raise Invalid("users - список имён")
                if any(u != "*" and not USER_RE.match(u) for u in users):
                    raise Invalid(f"Неверное имя пользователя у хоста {device.name or iid}")
                host.users = ["*"] if "*" in users else list(dict.fromkeys(users))
                if not host.users:
                    continue
            hosts.append(host)
        if not hosts:
            raise Invalid({"delete": "Не выбраны снимки", "restore": "Не выбраны снимки",
                           "backup": "Не выбраны пользователи"}.get(action, "Не выбраны хосты"))
        run = _Run(client_id, run_id, action, hosts, options, owner)
        with self._lock:
            if run_id in self._runs:
                raise Invalid("Запуск с таким номером уже идёт")
            if action != "scan":
                taken = [host.device.name or host.iid for host in hosts if host.iid in self._busy]
                if taken:
                    raise Busy("Хосты заняты другой операцией: " + ", ".join(taken))
                for host in hosts:
                    self._busy[host.iid] = run_id
            self._runs[run_id] = run
        for host in hosts:
            self._emit(run, host.iid, state="queued", phase="В очереди", percent=None, error="", warnings=[])
        run.thread = CtxThread(target=self._work, args=(run,), name="snapshots", daemon=True)
        run.thread.start()
        return {"run_id": run_id, "hosts": len(hosts)}

    @staticmethod
    def _options(action: str, options: dict[str, Any], owner: Any) -> dict[str, Any]:
        if not isinstance(options, dict):
            raise Invalid("options - объект")
        result: dict[str, Any] = {}

        def flag(key: str, default: bool) -> bool:
            value = options.get(key, default)
            if not isinstance(value, bool):
                raise Invalid(f"{key} - логическое значение")
            return value

        if action == "create":
            targets = options.get("targets", list(TARGETS))
            if not isinstance(targets, list) or not targets or any(t not in TARGETS for t in targets):
                raise Invalid("Цели снимка: root и/или home")
            result["targets"] = [t for t in TARGETS if t in targets]
            for key, limit in (("name", 100), ("comment", 500)):
                value = options.get(key, "")
                if not isinstance(value, str) or len(value) > limit:
                    raise Invalid(f"{key}: строка до {limit} символов")
                result[key] = value.strip()
        if action == "restore":
            result["reboot"] = flag("reboot", False)
            result["logout"] = flag("logout", False)
        if action == "backup":
            result["directory"] = str(profiles.check_directory(options.get("directory")))
            result["skip_cache"] = flag("skip_cache", True)
        if action in ("deploy", "skel"):
            mode = options.get("mode", "replace")
            if mode not in ("replace", "merge"):
                raise Invalid("mode: replace или merge")
            handle, size, meta = profiles.open_archive(options.get("archive"), owner)
            handle.close()
            result.update(archive=str(profiles.check_archive(options["archive"])), mode=mode, size=size)
            if action == "deploy":
                user = options.get("user") or meta.get("user") or ""
                if not isinstance(user, str) or not USER_RE.match(user):
                    raise Invalid("Не указан пользователь хоста")
                result["user"] = user
                result["force"] = flag("force", False)
                result["logout"] = flag("logout", False)
        return result

    def _connect_settings(self) -> ConnectSettings:
        settings = self._settings().get("ssh") or {}

        def number(key: str, default: int, low: int, high: int) -> int:
            value = settings.get(key, default)
            return value if type(value) is int and low <= value <= high else default

        return ConnectSettings(ssh_port=number("port", 22, 1, 65535),
                               connect_timeout=number("connect_timeout", 5, 1, 600),
                               auth_timeout=number("ssh_connect_timeout", 10, 1, 600))

    # ------------------------------------------------------------------ события

    def _event(self, run: _Run, kind: str, data: dict[str, Any]) -> None:
        self._publish(kind, {"client_id": run.client_id, "run_id": run.run_id, **data})

    def _emit(self, run: _Run, iid: str, **values: Any) -> None:
        with run.lock:
            run.pending.setdefault(iid, {"iid": iid}).update(values)

    def _log(self, run: _Run, host: _Host, message: str) -> None:
        with run.lock:
            run.logs.append({"iid": host.iid, "host": host.device.name or host.device.host, "message": message})

    def _flush(self, run: _Run) -> None:
        # Порция публикуется под той же блокировкой: итог запуска не обгонит последние состояния.
        with run.lock:
            items, run.pending = list(run.pending.values()), {}
            logs, run.logs = run.logs, []
            if items:
                self._event(run, "snapshots.hosts", {"items": items})
            if logs:
                self._event(run, "snapshots.log", {"entries": logs})

    # ------------------------------------------------------------------ работа

    def _work(self, run: _Run) -> None:
        stop = threading.Event()

        def flusher() -> None:
            while not stop.wait(FLUSH_INTERVAL):
                self._flush(run)

        flushing = CtxThread(target=flusher, name="snapshots-flush", daemon=True)
        flushing.start()
        futures: list[Future] = []
        try:
            workers = max(1, min(256, int(self._threads() or 1)))
            run.pool = TrackedThreadPoolExecutor(max_workers=workers, thread_name_prefix="snapshots",
                                                 label="Снимки ФС", ephemeral=True)
            for host in run.hosts:
                futures.append(run.pool.submit(self._host_task, run, host, metadata={
                    "type": "snapshots", "action": ACTION_LABELS[run.action],
                    "host": host.device.host, "device": host.device.name}))
            run.pool.shutdown(wait=True)
        except Exception as error:  # noqa: BLE001 - запуск не роняет ядро
            for host in run.hosts:
                self._emit(run, host.iid, state="failed", error=f"Ошибка запуска: {type(error).__name__}")
        finally:
            for future, host in zip(futures, run.hosts):
                if future.cancelled():
                    self._emit(run, host.iid, state="cancelled", phase="Отменено", percent=None)
                    with run.lock:
                        run.failed += 1
            stop.set()
            flushing.join(1)
            self._flush(run)
            aborted = run.cancel.is_set() or run.hard.is_set()
            if not run.detach.is_set():
                self._event(run, "snapshots.finished", {"aborted": aborted, "ok": run.ok, "failed": run.failed})
            with self._lock:
                self._runs.pop(run.run_id, None)
                for host in run.hosts:
                    if self._busy.get(host.iid) == run.run_id:
                        self._busy.pop(host.iid, None)

    def _host_task(self, run: _Run, host: _Host) -> None:
        if run.cancel.is_set() or run.hard.is_set():
            self._emit(run, host.iid, state="cancelled", phase="Отменено", percent=None)
            with run.lock:
                run.failed += 1
            return
        ok = False
        try:
            ok = self._host_run(run, host)
        except Aborted:
            self._emit(run, host.iid, state="cancelled", phase="Отменено", percent=None)
        except Exception as error:  # noqa: BLE001 - ошибка хоста видна в его строке
            self._emit(run, host.iid, state="failed", phase="Ошибка", error=f"{type(error).__name__}: {error}")
            self._log(run, host, f"ошибка: {type(error).__name__}")
        finally:
            with run.lock:
                own = [c for c in run.connections if c.device is host.device]
            for connection in own:
                self._release(run, connection)
        with run.lock:
            if ok:
                run.ok += 1
            else:
                run.failed += 1

    def _connect(self, run: _Run, host: _Host) -> HostConnection:
        connection = HostConnection(host.device, self._connect_settings(), run.hard)
        with run.lock:
            run.connections.add(connection)
        try:
            return connection.open()
        except BaseException:
            with run.lock:
                run.connections.discard(connection)
            raise

    def _release(self, run: _Run, connection: HostConnection | None) -> None:
        if connection is None:
            return
        with run.lock:
            run.connections.discard(connection)
        connection.close()

    def _fail(self, run: _Run, host: _Host, error: str, phase: str = "Ошибка") -> bool:
        self._emit(run, host.iid, state="failed", phase=phase, error=error)
        self._log(run, host, f"ошибка: {error}")
        return False

    def _host_run(self, run: _Run, host: _Host) -> bool:
        self._emit(run, host.iid, state="connecting", phase="Подключение", percent=None)
        try:
            connection = self._connect(run, host)
        except RemoteError as error:
            return self._fail(run, host, str(error), "Нет связи")
        if run.action == "scan":
            return self._scan(run, host, connection)
        if run.action == "backup":
            return self._backup(run, host, connection)
        if run.action in ("deploy", "skel"):
            return self._deploy(run, host, connection)
        return self._operation(run, host, connection)

    def _scan(self, run: _Run, host: _Host, connection: HostConnection) -> bool:
        self._emit(run, host.iid, state="running", phase="Поиск снимков", percent=None)
        try:
            data = connection.scan()
        except RemoteError as error:
            return self._fail(run, host, str(error))
        active = data.get("active") if isinstance(data.get("active"), dict) else None
        if active and active.get("state") not in TERMINAL:
            phase = f"Идёт операция: {active.get('phase') or active.get('action') or ''}".strip()
        else:
            phase = "Готово"
        self._emit(run, host.iid, state="done", phase=phase, percent=None, scan=data)
        count = sum(len(target.get("snapshots") or []) for target in data.get("targets") or [])
        users = len(data.get("users") or [])
        self._log(run, host, f"снимков: {count}, пользователей: {users}")
        return True

    # ------------------------------------------------------------------ снимки томов

    def _host_op(self, run: _Run, host: _Host) -> dict[str, Any]:
        op: dict[str, Any] = {"op": uuid.uuid4().hex[:16], "action": run.action}
        if run.action == "create":
            op["items"] = [{"target": target} for target in run.options["targets"]]
            op["name"] = run.options.get("name", "")
            op["comment"] = run.options.get("comment", "")
        else:
            op["items"] = [{"target": t, "snapshot": s} for t, s in host.targets.items()]
            op["reboot"] = bool(run.options.get("reboot"))
            op["logout"] = bool(run.options.get("logout"))
        return op

    def _operation(self, run: _Run, host: _Host, connection: HostConnection) -> bool:
        if run.cancel.is_set():
            self._emit(run, host.iid, state="cancelled", phase="Отменено", percent=None)
            return False
        op = self._host_op(run, host)
        label = ACTION_LABELS[run.action].lower()
        self._emit(run, host.iid, state="running", phase="Запуск", percent=0.0)
        try:
            reply = connection.start(op)
        except RemoteError as error:
            return self._fail(run, host, f"{label}: {error}")
        boot = str(reply.get("boot_id") or "")
        self._log(run, host, f"{label}: запущено на хосте")
        state, connection = self._watch(run, host, connection, op["op"])
        if state is None:
            return False
        final = str(state.get("state") or "")
        for warning in state.get("warnings") or []:
            self._log(run, host, str(warning))
        if final == "rebooting":
            return self._await_reboot(run, host, connection, boot)
        if final == "failed":
            self._log(run, host, f"ошибка: {state.get('error') or 'операция не выполнена'}")
        elif final == "cancelled":
            self._log(run, host, "отменено")
        else:
            self._log(run, host, "готово")
        if not run.detach.is_set() and connection is not None:
            # Список снимков после операции: новый снимок, удалённый, «до восстановления».
            try:
                self._emit(run, host.iid, scan=connection.scan())
            except (RemoteError, Aborted):
                pass
        return final == "done"

    def _expects_reboot(self, run: _Run) -> bool:
        return run.action == "restore" and bool(run.options.get("reboot"))

    def _watch(self, run: _Run, host: _Host, connection: HostConnection,
               op_id: str) -> tuple[dict[str, Any] | None, HostConnection | None]:
        """Наблюдение за операцией до итога и текущее соединение; итог None - наблюдение прекращено."""
        cancel_sent = False
        last: dict[str, Any] = {}
        last_beat: Any = None
        beat_at = time.monotonic()
        while True:
            if run.detach.is_set():
                return None, connection
            status = connection.status(op_id)
            if status is None:
                # Связь пропала, когда система уже менялась и перезагрузка заказана: хост ушёл
                # в перезагрузку раньше, чем ядро прочитало это из файла хода.
                if last.get("state") == "rebooting" or (self._expects_reboot(run) and last
                                                        and not last.get("cancellable", True)):
                    return {**last, "state": "rebooting"}, connection
                fresh = self._reconnect(run, host, connection, op_id)
                if fresh is None:
                    if not run.detach.is_set():
                        self._emit(run, host.iid, state="lost", phase="Нет связи",
                                   error="Связь с хостом прервалась. Операция продолжается на хосте, "
                                         "её итог покажет «Найти снимки»")
                        self._log(run, host, "связь прервалась, операция продолжается на хосте")
                    return None, None
                connection = fresh
                continue
            last = status
            state = str(status.get("state") or "")
            values = {
                "state": state if state in TERMINAL and state != "rebooting" else "running",
                "phase": str(status.get("phase") or ""),
                "percent": status.get("percent") if isinstance(status.get("percent"), (int, float)) else None,
                "cancellable": bool(status.get("cancellable")),
                "warnings": [str(w) for w in status.get("warnings") or []],
                "error": str(status.get("error") or ""),
            }
            if state in TERMINAL:
                if state != "rebooting":
                    self._emit(run, host.iid, **values)
                return status, connection
            self._emit(run, host.iid, **values)
            if run.cancel.is_set() and not cancel_sent:
                cancel_sent = True
                if status.get("cancellable"):
                    connection.cancel(op_id)
                    self._log(run, host, "отправлена отмена")
                else:
                    self._log(run, host, "операцию уже нельзя прервать: система меняется")
            if status.get("updated") != last_beat:
                last_beat, beat_at = status.get("updated"), time.monotonic()
            elif time.monotonic() - beat_at > STALE_AFTER:
                self._emit(run, host.iid, state="failed", phase="Ошибка",
                           error="Операция на хосте перестала отвечать")
                return {"state": "failed", "error": "Операция на хосте перестала отвечать"}, connection
            if run.detach.wait(POLL_INTERVAL):
                return None, connection

    def _reconnect(self, run: _Run, host: _Host, connection: HostConnection,
                   op_id: str) -> HostConnection | None:
        self._release(run, connection)
        self._emit(run, host.iid, phase="Переподключение")
        deadline = time.monotonic() + RECONNECT_WINDOW
        while time.monotonic() < deadline and not run.detach.is_set() and not run.hard.is_set():
            try:
                fresh = self._connect(run, host)
            except (RemoteError, Aborted):
                if run.detach.wait(3.0):
                    return None
                continue
            if fresh.status(op_id) is not None:
                return fresh
            self._release(run, fresh)
            return None
        return None

    def _await_reboot(self, run: _Run, host: _Host, connection: HostConnection | None, boot: str) -> bool:
        """Восстановление сделано, хост перезагружается: дождаться его и проверить итог на хосте."""
        self._emit(run, host.iid, state="running", phase="Перезагрузка хоста", percent=100.0,
                   cancellable=False, error="")
        self._log(run, host, "восстановлено, хост перезагружается")
        self._release(run, connection)
        deadline = time.monotonic() + REBOOT_WINDOW
        while time.monotonic() < deadline:
            if run.detach.wait(REBOOT_POLL):
                return False
            try:
                fresh = self._connect(run, host)
            except (RemoteError, Aborted):
                self._emit(run, host.iid, phase="Ожидание хоста после перезагрузки")
                continue
            try:
                data = fresh.scan()
            except (RemoteError, Aborted):
                self._release(run, fresh)
                continue
            self._release(run, fresh)
            if boot and data.get("boot_id") == boot:
                continue  # хост ещё не перезагрузился
            self._emit(run, host.iid, scan=data)
            targets = {t.get("target"): t for t in data.get("targets") or [] if isinstance(t, dict)}
            missing = []
            for target, snapshot in host.targets.items():
                last = (targets.get(target) or {}).get("last_restore") or {}
                if last.get("snapshot") != snapshot or (boot and last.get("boot_id") and last.get("boot_id") != boot):
                    missing.append("/" if target == "root" else "/home")
            if missing:
                return self._fail(run, host, "После перезагрузки восстановление не подтверждено: " + ", ".join(missing))
            self._emit(run, host.iid, state="done", phase="Восстановлено, хост перезагружен", percent=100.0)
            self._log(run, host, "хост перезагружен, восстановление подтверждено")
            return True
        self._emit(run, host.iid, state="lost", phase="Нет связи",
                   error=f"Хост не вернулся после перезагрузки за {int(REBOOT_WINDOW // 60)} мин")
        self._log(run, host, "хост не вернулся после перезагрузки")
        return False

    # ------------------------------------------------------------------ папки пользователей

    def _backup(self, run: _Run, host: _Host, connection: HostConnection) -> bool:
        self._emit(run, host.iid, state="running", phase="Пользователи хоста", percent=0.0)
        try:
            available = {user["name"]: user for user in connection.users() if user.get("name")}
        except RemoteError as error:
            return self._fail(run, host, str(error))
        names = list(available) if host.users == ["*"] else host.users
        errors = [f"{name}: нет на хосте" for name in names if name not in available]
        names = [name for name in names if name in available]
        if not names and not errors:
            return self._fail(run, host, "На хосте нет пользователей с домашними каталогами")
        directory = profiles.check_directory(run.options["directory"])
        saved: list[str] = []
        for index, name in enumerate(names):
            phase = f"Сохранение {name}"
            self._emit(run, host.iid, phase=phase, percent=round(index * 100.0 / len(names), 1))
            total = [0]

            def progress(done: int, all_bytes: int, index: int = index, phase: str = phase) -> None:
                if all_bytes > 0:
                    total[0] = all_bytes
                    part = min(1.0, done / all_bytes)
                    self._emit(run, host.iid, phase=phase, percent=round((index + part) * 100.0 / len(names), 1))

            try:
                writer = profiles.ArchiveWriter(directory, host.device.name or host.device.host, name, run.owner).open()
            except OSError as error:
                errors.append(f"{name}: файл не создан ({error.strerror or type(error).__name__})")
                continue
            try:
                connection.stream(["profile-backup", name, _encode({"skip_cache": run.options["skip_cache"]})],
                                  download=writer, on_progress=progress)
                path = writer.commit({
                    "host": host.device.name or host.device.host, "host_address": host.device.host,
                    "host_iid": host.iid, "user": name, "uid": available[name].get("uid"),
                    "source_bytes": total[0], "skip_cache": run.options["skip_cache"]})
            except Aborted:
                writer.discard()
                raise
            except (RemoteError, OSError) as error:
                writer.discard()
                errors.append(f"{name}: {error}")
                self._log(run, host, f"{name}: {error}")
                continue
            saved.append(path)
            self._log(run, host, f"{name}: сохранено {path} ({_size(writer.size)})")
        if errors:
            self._emit(run, host.iid, saved=saved)
            return self._fail(run, host, "; ".join(errors))
        self._emit(run, host.iid, state="done", phase=f"Сохранено папок: {len(saved)}", percent=100.0, saved=saved)
        return True

    def _deploy(self, run: _Run, host: _Host, connection: HostConnection) -> bool:
        options = run.options
        if run.action == "deploy":
            params = {"kind": "user", "user": options["user"], "mode": options["mode"], "force": options["force"],
                      "logout": options["logout"]}
            where = f"папку пользователя {options['user']}"
        else:
            params = {"kind": "skel", "mode": options["mode"]}
            where = "/etc/skel"
        self._emit(run, host.iid, state="running", phase="Передача архива", percent=0.0)

        def progress(sent: int, size: int) -> None:
            if size > 0:
                self._emit(run, host.iid, percent=round(min(99.0, sent * 100.0 / size), 1),
                           phase="Передача архива" if sent < size else "Распаковка")

        try:
            handle, size, _meta = profiles.open_archive(options["archive"], run.owner)
        except (NotFound, Invalid, OSError) as error:
            return self._fail(run, host, str(error))
        try:
            reply = connection.stream(["profile-restore", _encode(params)], upload=handle, upload_size=size,
                                      on_progress=progress) or {}
        except RemoteError as error:
            return self._fail(run, host, str(error))
        finally:
            handle.close()
        dest = reply.get("dest") or where
        ended = [str(name) for name in reply.get("ended") or []]
        warnings = [str(text) for text in reply.get("warnings") or []]
        if ended:
            self._log(run, host, "завершён сеанс: " + ", ".join(ended))
        for text in warnings:
            self._log(run, host, text)
        self._emit(run, host.iid, state="done", phase=f"Развёрнуто: {dest}", percent=100.0, warnings=warnings)
        self._log(run, host, f"архив развёрнут в {dest} ({'замена' if options['mode'] == 'replace' else 'слияние'})")
        return True

    # ------------------------------------------------------------------ отмена

    def _abort(self, run: _Run, detach: bool = False) -> None:
        run.cancel.set()
        if detach:
            run.detach.set()
        if run.action in STREAMING or detach:
            run.hard.set()
            with run.lock:
                connections = list(run.connections)
            for connection in connections:
                connection.close()
        if run.pool is not None:
            run.pool.shutdown(wait=False, cancel_futures=True)

    def cancel(self, run_id: str, client_id: str | None = None) -> bool:
        with self._lock:
            run = self._runs.get(run_id)
        if run is None or (client_id and run.client_id != client_id):
            return False
        self._abort(run)
        return True

    def cancel_client(self, client_id: str) -> None:
        with self._lock:
            runs = [run for run in self._runs.values() if run.client_id == client_id]
        for run in runs:
            self._abort(run, detach=True)

    def stop(self, timeout: float = 10.0) -> None:
        with self._lock:
            runs = list(self._runs.values())
        for run in runs:
            self._abort(run, detach=True)
        deadline = time.monotonic() + timeout
        for run in runs:
            if run.thread is not None:
                run.thread.join(max(0.0, deadline - time.monotonic()))
