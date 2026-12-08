"""Запуски редактора разделов для окон.

Действия (action):
- inspect - разметка хоста (команда inspect скрипта клонирования), ядро помнит её INSPECT_TTL секунд
  с последнего обращения: по ней preview() проверяет очередь окна;
- apply - очередь операций: свежий анализ (разметка изменилась после того, что видело окно, - отказ
  с новым анализом), повторная проверка очереди, замок хоста (общий с клонированием, занят при
  «Снимках ФС»), part-apply по шагам, затем анализ заново;
- mount, unmount - подключить или отключить раздел (unmount с force завершает всё, что его держит),
  затем анализ заново;
- efi_inspect - записи загрузки EFI и файлы разделов EFI (efi-inspect скрипта), ядро помнит их так
  же, как анализ разметки: по ним efi_plan() и efi_rebuild() проверяют и дополняют состояние окна;
- efi_apply - желаемое состояние записей (efi.plan): свежее чтение записей (изменились после того,
  что видело окно, - отказ), замок хоста, efi-apply по шагам, затем записи заново.

События (у всех client_id, run_id, iid):
- partitions.state {state, phase} - connecting, inspecting, applying, done, failed;
- partitions.step {index, state, text} - ход шага очереди (running, done, failed);
- partitions.inspect {inspect, fingerprint} - анализ хоста;
- partitions.efi {efi, fingerprint} - записи загрузки EFI хоста;
- partitions.finished {action, ok, error, done, notes, stale} - итог (последним).
"""

from __future__ import annotations

import base64
import json
import logging
import re
import threading
import time
import uuid
from dataclasses import dataclass, field
from typing import Any, Callable

from core.commands.device import Device
from core.context import CtxThread
from core.errors import Busy, Invalid, NotFound
from core.hosts.clone.remote import Aborted, CloneConnection, ConnectSettings, RemoteError
from core.hosts.clone.service import Stale
from core.hosts.partitions import efi, model

log = logging.getLogger(__name__)

ACTIONS = ("inspect", "apply", "mount", "unmount", "efi_inspect", "efi_apply")
# Действия только для чтения: не занимают хост и прерываются вместе с окном.
READ_ACTIONS = ("inspect", "efi_inspect")
INSPECT_TTL = 30 * 60
RUN_ID_RE = re.compile(r"^[0-9A-Za-z][0-9A-Za-z._-]{0,63}$")
# Замок хоста на время очереди: операции с большими разделами (проверка, перемещение) идут часами.
LEASE_TTL = 24 * 3600
LABELS = {"inspect": "Анализ разметки", "apply": "Применение операций", "mount": "Подключение раздела",
          "unmount": "Отключение раздела", "efi_inspect": "Чтение записей загрузки EFI",
          "efi_apply": "Изменение записей загрузки EFI"}


def _is_node_ref(iid: str) -> bool:
    from protocol.hosts import split_host_ref

    return split_host_ref(iid)[0] is not None


def _encode(data: dict[str, Any]) -> str:
    return base64.b64encode(json.dumps(data, ensure_ascii=False).encode("utf-8")).decode("ascii")


@dataclass(eq=False)
class _Run:
    client_id: str
    run_id: str
    iid: str
    action: str
    device: Device
    body: dict[str, Any] = field(default_factory=dict)
    abort: threading.Event = field(default_factory=threading.Event)
    connection: CloneConnection | None = None
    thread: threading.Thread | None = None
    state: dict[str, Any] = field(default_factory=dict)
    steps: dict[int, dict[str, Any]] = field(default_factory=dict)
    finished: dict[str, Any] | None = None


class PartitionService:
    def __init__(self, publish: Callable[[str, dict], Any], hosts: Callable[[str], dict],
                 settings: Callable[[], dict[str, Any]], has_stream: Callable[[str], bool] | None = None,
                 clone_busy: Callable[[str], bool] | None = None) -> None:
        self._publish = publish
        self._hosts = hosts
        self._settings = settings
        self._has_stream = has_stream or (lambda _client: False)
        self._clone_busy = clone_busy or (lambda _iid: False)
        self._lock = threading.Lock()
        self._runs: dict[str, _Run] = {}
        self._busy: dict[str, str] = {}
        self._inspections: dict[str, tuple[float, dict[str, Any]]] = {}
        self._efi: dict[str, tuple[float, dict[str, Any]]] = {}

    # ------------------------------------------------------------------ анализ в памяти

    def remember(self, iid: str, data: dict[str, Any]) -> None:
        with self._lock:
            self._inspections[iid] = (time.monotonic(), data)

    def inspection(self, iid: str) -> dict[str, Any]:
        now = time.monotonic()
        with self._lock:
            entry = self._inspections.get(iid)
            if entry is None or now - entry[0] > INSPECT_TTL:
                raise Stale("Анализ разметки устарел или не выполнялся: обновите разметку", [iid])
            self._inspections[iid] = (now, entry[1])
            return entry[1]

    def remember_efi(self, iid: str, data: dict[str, Any]) -> None:
        with self._lock:
            self._efi[iid] = (time.monotonic(), data)

    def efi_inspection(self, iid: str) -> dict[str, Any]:
        now = time.monotonic()
        with self._lock:
            entry = self._efi.get(iid)
            if entry is None or now - entry[0] > INSPECT_TTL:
                raise Stale("Записи загрузки EFI устарели или не читались: обновите их", [iid])
            self._efi[iid] = (now, entry[1])
            return entry[1]

    def efi_plan(self, body: dict[str, Any]) -> dict[str, Any]:
        """Проверка состояния окна: шаги текстом, предупреждения и ошибки (без самих шагов)."""
        iid = body.get("iid")
        if not isinstance(iid, str) or not iid:
            raise Invalid("Нужен iid хоста")
        data = self.efi_inspection(iid)
        try:
            result = efi.plan(data, body.get("desired"))
        except model.ModelError as error:
            raise Invalid(str(error)) from None
        result.pop("steps", None)
        result["fingerprint"] = efi.fingerprint(data)
        result["iid"] = iid
        return result

    def efi_rebuild(self, body: dict[str, Any]) -> dict[str, Any]:
        iid = body.get("iid")
        if not isinstance(iid, str) or not iid:
            raise Invalid("Нужен iid хоста")
        data = self.efi_inspection(iid)
        try:
            result = efi.rebuild(data, body.get("desired"))
        except model.ModelError as error:
            raise Invalid(str(error)) from None
        result["iid"] = iid
        return result

    def busy(self, iid: str) -> bool:
        with self._lock:
            return iid in self._busy

    def preview(self, body: dict[str, Any]) -> dict[str, Any]:
        iid = body.get("iid")
        if not isinstance(iid, str) or not iid:
            raise Invalid("Нужен iid хоста")
        inspect = self.inspection(iid)
        try:
            result = model.simulate(inspect, body.get("operations") or [])
        except model.ModelError as error:
            raise Invalid(str(error)) from None
        result.pop("steps", None)
        result["fingerprint"] = model.fingerprint(inspect)
        result["iid"] = iid
        return result

    # ------------------------------------------------------------------ запуск

    def _device(self, iid: Any) -> Device:
        if not isinstance(iid, str) or not iid:
            raise Invalid("Нужен iid хоста")
        if _is_node_ref(iid):
            raise Invalid("Хосты нод не поддерживаются")
        try:
            return Device.from_host(self._hosts(iid))
        except Exception:  # noqa: BLE001 - хоста нет в списке
            raise NotFound(f"Хост не найден: {iid}") from None

    def start(self, client_id: str, body: dict[str, Any]) -> dict[str, Any]:
        run_id = str(body.get("run_id") or "")
        action = str(body.get("action") or "")
        if not RUN_ID_RE.match(run_id):
            raise Invalid("Неверный номер запуска")
        if action not in ACTIONS:
            raise Invalid(f"Неизвестное действие: {action}")
        iid = body.get("iid")
        device = self._device(iid)
        if action == "apply":
            operations = body.get("operations")
            if not isinstance(operations, list) or not operations:
                raise Invalid("Очередь операций пуста")
            if body.get("confirm") is not True:
                raise Invalid("Операции нужно подтвердить")
            inspect = self.inspection(iid)
            if body.get("fingerprint") != model.fingerprint(inspect):
                raise Stale("Разметка хоста обновилась: проверьте очередь", [iid])
            try:
                checked = model.simulate(inspect, operations)
            except model.ModelError as error:
                raise Invalid(str(error)) from None
            if not checked["ok"]:
                bad = next(item for item in checked["operations"] if item["error"])
                raise Invalid("Операция %d: %s" % (bad["index"] + 1, bad["error"]))
        elif action == "efi_apply":
            if body.get("confirm") is not True:
                raise Invalid("Изменения нужно подтвердить")
            data = self.efi_inspection(iid)
            if body.get("fingerprint") != efi.fingerprint(data):
                raise Stale("Записи загрузки на хосте обновились: проверьте изменения", [iid])
            try:
                checked = efi.plan(data, body.get("desired"))
            except model.ModelError as error:
                raise Invalid(str(error)) from None
            if not checked["ok"]:
                raise Invalid(checked["errors"][0]["text"])
            if not checked["steps"]:
                raise Invalid("Изменений нет")
        elif action in ("mount", "unmount"):
            part = body.get("device")
            if not isinstance(part, str) or not re.match(r"^/dev/[0-9A-Za-z/._-]{1,80}$", part):
                raise Invalid("Нужен путь раздела (/dev/...)")
            point = body.get("point") or ""
            if point and (not isinstance(point, str) or not point.startswith("/") or len(point) > 4096
                          or "\n" in point):
                raise Invalid("Точка подключения - абсолютный путь")
        run = _Run(client_id, run_id, iid, action, device, body)
        with self._lock:
            if run_id in self._runs:
                raise Invalid("Запуск с таким номером уже идёт")
            if action not in READ_ACTIONS:
                holder = self._busy.get(iid)
                if holder is not None:
                    raise Busy("С разметкой хоста уже работает другой запуск")
                if self._clone_busy(iid):
                    raise Busy("Хост занят клонированием разделов")
                self._busy[iid] = run_id
            self._runs[run_id] = run
        run.thread = CtxThread(target=self._work, args=(run,), name="partitions", daemon=True)
        run.thread.start()
        return {"run_id": run_id, "iid": iid, "action": action}

    def cancel(self, run_id: str, client_id: str | None = None) -> bool:
        """Прервать анализ; очередь операций не прерывается: шаг разметки остановить посередине нельзя."""
        with self._lock:
            run = self._runs.get(run_id)
        if run is None or (client_id and run.client_id != client_id) or run.action not in READ_ACTIONS:
            return False
        self._abort(run)
        return True

    def run_state(self, run_id: str, client_id: str | None = None) -> dict[str, Any]:
        with self._lock:
            run = self._runs.get(run_id)
        if run is None or (client_id and run.client_id != client_id):
            raise NotFound("Запуск не найден")
        return {"run_id": run_id, "iid": run.iid, "action": run.action, "state": dict(run.state),
                "steps": [dict(run.steps[i]) for i in sorted(run.steps)], "finished": run.finished}

    def client_gone(self, client_id: str) -> None:
        """Поток событий окна закрыт: анализ прекращается, операции с разметкой доходят до конца."""
        with self._lock:
            runs = [run for run in self._runs.values() if run.client_id == client_id and run.action in READ_ACTIONS]
        for run in runs:
            self._abort(run)

    def stop(self, timeout: float = 10.0) -> None:
        with self._lock:
            runs = list(self._runs.values())
        for run in runs:
            self._abort(run)
        deadline = time.monotonic() + timeout
        for run in runs:
            if run.thread is not None:
                run.thread.join(max(0.0, deadline - time.monotonic()))

    @staticmethod
    def _abort(run: _Run) -> None:
        run.abort.set()
        if run.connection is not None:
            run.connection.close()

    # ------------------------------------------------------------------ события

    def _event(self, run: _Run, kind: str, data: dict[str, Any]) -> None:
        self._publish(kind, {"client_id": run.client_id, "run_id": run.run_id, "iid": run.iid, **data})

    def _state(self, run: _Run, state: str, phase: str) -> None:
        run.state = {"state": state, "phase": phase}
        self._event(run, "partitions.state", run.state)

    def _step(self, run: _Run, index: int, state: str, text: str) -> None:
        run.steps[index] = {"index": index, "state": state, "text": text}
        self._event(run, "partitions.step", run.steps[index])

    def _connect_settings(self) -> ConnectSettings:
        settings = self._settings().get("ssh") or {}

        def number(key: str, default: int, low: int, high: int) -> int:
            value = settings.get(key, default)
            return value if type(value) is int and low <= value <= high else default

        return ConnectSettings(ssh_port=number("port", 22, 1, 65535),
                               connect_timeout=number("connect_timeout", 5, 1, 600),
                               auth_timeout=number("ssh_connect_timeout", 10, 1, 600))

    # ------------------------------------------------------------------ работа

    def _work(self, run: _Run) -> None:
        result: dict[str, Any] = {"action": run.action, "ok": False, "error": "", "done": [], "notes": [],
                                  "stale": False}
        try:
            self._state(run, "connecting", "Подключение")
            connection = CloneConnection(run.device, self._connect_settings(), run.abort)
            run.connection = connection
            connection.open()
            if run.action == "inspect":
                self._inspect(run, connection)
            elif run.action == "apply":
                self._apply(run, connection, result)
            elif run.action == "efi_inspect":
                self._efi_inspect(run, connection)
            elif run.action == "efi_apply":
                self._efi_apply(run, connection, result)
            else:
                self._mount(run, connection, result)
            result["ok"] = not result["error"]
        except Aborted:
            result["error"] = "Прервано"
        except (RemoteError, Stale) as error:
            result["error"] = str(error) or type(error).__name__
            result["stale"] = isinstance(error, Stale)
        except Exception as error:  # noqa: BLE001 - причина уходит окну
            log.exception("Сбой запуска редактора разделов %s", run.run_id)
            result["error"] = f"{type(error).__name__}: {error}"
        finally:
            if run.connection is not None:
                run.connection.close()
            self._state(run, "done" if result["ok"] else "failed",
                        "Готово" if result["ok"] else (result["error"] or "Ошибка"))
            run.finished = result
            self._event(run, "partitions.finished", result)
            with self._lock:
                self._runs.pop(run.run_id, None)
                if self._busy.get(run.iid) == run.run_id:
                    self._busy.pop(run.iid, None)

    def _inspect(self, run: _Run, connection: CloneConnection, phase: str = "Анализ разметки") -> dict[str, Any]:
        self._state(run, "inspecting", phase)
        data = connection.run_script(["inspect"], timeout=600)
        data.pop("stale_keys", None)
        self.remember(run.iid, data)
        self._event(run, "partitions.inspect", {"inspect": data, "fingerprint": model.fingerprint(data)})
        return data

    def _apply(self, run: _Run, connection: CloneConnection, result: dict[str, Any]) -> None:
        fresh = self._inspect(run, connection, "Проверка разметки")
        if model.fingerprint(fresh) != run.body.get("fingerprint"):
            raise Stale("Разметка хоста изменилась после анализа: проверьте очередь и примените снова", [run.iid])
        busy = fresh.get("busy") or {}
        if busy.get("snapshots"):
            raise RemoteError("На хосте идёт операция «Снимков ФС»")
        checked = model.simulate(fresh, run.body["operations"])
        if not checked["ok"]:
            bad = next(item for item in checked["operations"] if item["error"])
            raise RemoteError("Операция %d: %s" % (bad["index"] + 1, bad["error"]))
        op = "part-" + uuid.uuid4().hex[:16]
        connection.run_script(["lease", op, str(LEASE_TTL)], timeout=60)
        try:
            self._state(run, "applying", "Выполнение операций")
            self._steps(run, connection, ["part-apply", _encode({"op": op, "steps": checked["steps"]})], result)
        finally:
            connection.run_quiet(["unlease", op], timeout=60)
        # Разметка после операций (и после сбоя): окно показывает, что получилось.
        try:
            self._inspect(run, connection, "Анализ разметки")
        except (RemoteError, Aborted) as error:
            result["notes"].append(f"Разметка не перечитана: {error}")

    def _steps(self, run: _Run, connection: CloneConnection, args: list[str],
               result: dict[str, Any]) -> dict[str, Any]:
        """Шаги на хосте потоком: ход шагов - события partitions.step, итог - done и notes результата."""
        channel = connection.channel(args, name="apply")
        channel.on_step = lambda index, state, text: self._step(run, int(index), state, text)
        channel.start()
        channel.finish_input()
        phase = ""
        while True:
            moved = channel.poll()
            if channel.phase and channel.phase != phase:
                phase = channel.phase
                self._state(run, "applying", phase)
            if channel.exited():
                break
            if not moved:
                time.sleep(0.05)
        try:
            reply = channel.result()
        except RemoteError as error:
            text = str(error)
            if "Связь с хостом прервалась" in text:
                text += ": операции могли выполниться частично, обновите данные"
            result["error"] = text
            reply = {}
        finally:
            channel.close()
        result["done"] = sorted(i for i, s in run.steps.items() if s["state"] == "done") if not reply \
            else reply.get("done") or []
        result["notes"] = reply.get("notes") or []
        return reply

    def _efi_inspect(self, run: _Run, connection: CloneConnection,
                     phase: str = "Чтение записей загрузки EFI") -> dict[str, Any]:
        self._state(run, "inspecting", phase)
        data = efi.annotate(connection.run_script(["efi-inspect"], timeout=300))
        self.remember_efi(run.iid, data)
        self._event(run, "partitions.efi", {"efi": data, "fingerprint": efi.fingerprint(data)})
        return data

    def _efi_apply(self, run: _Run, connection: CloneConnection, result: dict[str, Any]) -> None:
        fresh = self._efi_inspect(run, connection, "Проверка записей загрузки")
        if efi.fingerprint(fresh) != run.body.get("fingerprint"):
            raise Stale("Записи загрузки на хосте изменились: проверьте изменения и примените снова", [run.iid])
        checked = efi.plan(fresh, run.body.get("desired"))
        if not checked["ok"]:
            raise RemoteError(checked["errors"][0]["text"])
        op = "efi-" + uuid.uuid4().hex[:16]
        connection.run_script(["lease", op, "3600"], timeout=60)
        try:
            self._state(run, "applying", "Изменение записей загрузки")
            reply = self._steps(run, connection, ["efi-apply", _encode({"op": op, "steps": checked["steps"]})], result)
            if reply.get("created"):
                result["notes"].append("Созданы записи: " + ", ".join("Boot" + n for n in reply["created"]))
        finally:
            connection.run_quiet(["unlease", op], timeout=60)
        try:
            self._efi_inspect(run, connection, "Чтение записей загрузки EFI")
        except (RemoteError, Aborted) as error:
            result["notes"].append(f"Записи не перечитаны: {error}")

    def _mount(self, run: _Run, connection: CloneConnection, result: dict[str, Any]) -> None:
        unmount = run.action == "unmount"
        self._state(run, "applying", "Отключение раздела" if unmount else "Подключение раздела")
        params = {"device": run.body["device"]}
        if unmount:
            params["force"] = run.body.get("force") is True
        elif run.body.get("point"):
            params["point"] = run.body["point"]
        try:
            reply = connection.run_script(["part-unmount" if unmount else "part-mount", _encode(params)], timeout=300)
            result["notes"] = reply.get("notes") or []
        except RemoteError as error:
            result["error"] = str(error)
        try:
            self._inspect(run, connection, "Анализ разметки")
        except (RemoteError, Aborted) as error:
            result["notes"].append(f"Разметка не перечитана: {error}")
