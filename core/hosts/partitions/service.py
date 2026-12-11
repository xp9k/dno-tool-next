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
  что видело окно, - отказ), замок хоста, efi-apply по шагам, затем записи заново;
- agent_enter - режим обслуживания (agent.py): проверка хоста, образ агента, вход (kexec или пункт
  GRUB), ожидание агента, затем анализ; дальше все действия с хостом идут через агент;
- agent_leave - из агента в систему, ожидание системы, уборка следов входа, затем анализ;
- install_inspect - анализ разметки и проверка хоста для установки системы с образа ISO (сеть, GRUB);
- install - установка системы (core/hosts/install): свежий анализ, раздел для образа (новый в свободном
  месте или перезаписываемый), образ ISO потоком с компьютера ядра со сверкой SHA-256, ядро и initrd
  установщика в /boot и одноразовый пункт GRUB, перезагрузка и ожидание VNC установщика;
  Место written (образ уже записан в раздел раньше) пропускает создание раздела и запись образа;
- install_cleanup - убрать пункт установщика и его файлы в /boot (установку передумали запускать).

События (у всех client_id, run_id, iid):
- partitions.state {state, phase} - connecting, inspecting, applying, done, failed;
- partitions.step {index, state, text} - ход шага очереди (running, done, failed);
- partitions.inspect {inspect, fingerprint} - анализ хоста;
- partitions.efi {efi, fingerprint} - записи загрузки EFI хоста;
- partitions.install_support {support} - проверка хоста для установки (install-support скрипта);
- partitions.install {stage, done, total, address, port, password} - ход установки: write (запись
  образа), ready (пункт загрузки готов, хост не перезагружался), rebooting, vnc (экран установщика
  отвечает);
- partitions.finished {action, ok, error, done, notes, stale, vnc?} - итог (последним).
Без client_id и run_id: partitions.agent {iid, state, phase, method, address, since, error, note} -
состояние режима обслуживания хоста (agent.py).
"""

from __future__ import annotations

import base64
import hashlib
import json
import logging
import re
import socket
import threading
import time
import uuid
from dataclasses import dataclass, field
from typing import Any, Callable

from core.commands.device import Device
from core.context import CtxThread
from core import session_user
from core.errors import Busy, Invalid, NotFound
from core.hosts.clone.remote import WINDOW, Aborted, CloneConnection, ConnectSettings, RemoteError
from core.hosts.clone.service import Stale
from core.hosts.partitions import efi, model
from core.hosts.install import iso as install_iso
from core.hosts.install import plan as install_plan
from core.hosts.partitions.agent import AGENT_POLL, AGENT_WINDOW, AgentSession, AgentSessions, new_session

log = logging.getLogger(__name__)

ACTIONS = ("inspect", "apply", "mount", "unmount", "efi_inspect", "efi_apply", "agent_enter", "agent_leave",
           "install_inspect", "install", "install_cleanup")
# Действия только для чтения: не занимают хост и прерываются вместе с окном.
READ_ACTIONS = ("inspect", "efi_inspect", "install_inspect")
# Окно может прервать и установку: запись образа (раздел остаётся с частью образа, пункта загрузки
# ещё нет) и ожидание установщика (хост уже перезагружен).
CANCEL_ACTIONS = READ_ACTIONS + ("install",)
# Установщик с образа: ожидание его экрана VNC после перезагрузки (живая система с образа на диске
# грузится несколько минут), порт Xvnc установщика (дисплей :1).
INSTALL_WINDOW = 20 * 60
INSTALL_POLL = 5.0
INSTALL_VNC_PORT = 5901
# Окно, открытое заново: столько секунд ждать ответа экрана установщика на хосте.
INSTALL_PROBE = 2.0
INSTALL_READ = 1024 * 1024
# Запись образа: столько секунд хост не принимает данные (окно канала не открывается) - связь считается
# потерянной, запуск освобождает хост (иначе он ждал бы мёртвое соединение бесконечно).
INSTALL_STALL = 120
# Загрузка живого образа в память: память хоста сверх корня образа (установщик и его программы).
INSTALL_RAM_SPARE = 2 * 1024 ** 3
INSPECT_TTL = 30 * 60
RUN_ID_RE = re.compile(r"^[0-9A-Za-z][0-9A-Za-z._-]{0,63}$")
# Замок хоста на время очереди: операции с большими разделами (проверка, перемещение) идут часами.
LEASE_TTL = 24 * 3600
LABELS = {"inspect": "Анализ разметки", "apply": "Применение операций", "mount": "Подключение раздела",
          "unmount": "Отключение раздела", "efi_inspect": "Чтение записей загрузки EFI",
          "efi_apply": "Изменение записей загрузки EFI", "agent_enter": "Вход в режим обслуживания",
          "agent_leave": "Возврат в систему", "install_inspect": "Проверка хоста для установки",
          "install": "Установка системы", "install_cleanup": "Уборка пункта установщика"}


def _is_node_ref(iid: str) -> bool:
    from protocol.hosts import split_host_ref

    return split_host_ref(iid)[0] is not None


def _encode(data: dict[str, Any]) -> str:
    return base64.b64encode(json.dumps(data, ensure_ascii=False).encode("utf-8")).decode("ascii")


class _BackInSystem(Exception):
    """Хост загрузился обратно в систему вместо агента; connection - соединение с системой."""

    def __init__(self, connection: CloneConnection) -> None:
        super().__init__("back in system")
        self.connection = connection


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
    # Установка: образ (install_iso.IsoInfo) и пользователь программы, от имени которого он читается.
    iso: Any = None
    owner: Any = None
    # Последнее событие установки (этап, ход записи, экран VNC): окно, подключившееся к запуску позже, видит его.
    install: dict[str, Any] = field(default_factory=dict)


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
        # Экран установщика последней установки хоста {address, port, password}: окно, открытое после
        # конца запуска, подключается к нему с паролем этой установки.
        self._installers: dict[str, dict[str, Any]] = {}
        # Образы, записанные в разделы хоста раньше (install-images при проверке хоста): раздел -> IsoInfo.
        self._images: dict[str, dict[str, Any]] = {}
        self.agents = AgentSessions(publish)
        # Анализ хоста в системе передаётся клонированию: «Восстановить из образа» строит план и запуск
        # клонирования по разметке, которую видит окно (анализ из агента не передаётся: клонирование
        # хосты в режиме обслуживания не берёт).
        self.inspected: Callable[[str, dict[str, Any]], None] = lambda _iid, _data: None
        # Установка с образа: срок ожидания и порт VNC установщика (тесты подставляют свои).
        self.install_window = INSTALL_WINDOW
        self.install_poll = INSTALL_POLL
        self.install_vnc_port = INSTALL_VNC_PORT
        self.install_stall = INSTALL_STALL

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
        """Хост занят запуском редактора или в режиме обслуживания (клонирование его не берёт)."""
        with self._lock:
            if iid in self._busy:
                return True
        return self.agents.get(iid) is not None

    def agent_items(self) -> dict[str, Any]:
        return {"items": self.agents.items()}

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

    # ------------------------------------------------------------------ установка с образа

    @staticmethod
    def open_iso(path: Any, owner: Any = None) -> dict[str, Any]:
        """Сведения об образе ISO на компьютере ядра (файл читается от имени пользователя программы)."""
        try:
            info = install_iso.read_iso(path, owner)
        except install_iso.IsoError as error:
            if str(error).startswith("Нет файла"):
                raise NotFound(str(error)) from None
            raise Invalid(str(error)) from None
        return info.as_dict()

    def install_targets(self, body: dict[str, Any]) -> dict[str, Any]:
        """Места для образа размера size по анализу хоста (install_plan.choices) и разметка для полос окна
        (disks, как в ответе preview редактора)."""
        iid = body.get("iid")
        if not isinstance(iid, str) or not iid:
            raise Invalid("Нужен iid хоста")
        size = body.get("size") or 0
        if type(size) is not int or size < 0:
            raise Invalid("size - размер образа (0 - файла нет, только разделы с образом)")
        iso_uuid = body.get("uuid") or ""
        if not isinstance(iso_uuid, str):
            raise Invalid("uuid образа - строка")
        inspect = self.inspection(iid)
        disks = install_plan.layout(inspect)
        with self._lock:
            images = dict(self._images.get(iid) or {})
        return {"iid": iid, "need": install_plan.iso_bytes(size) if size else 0, "disks": disks,
                "items": install_plan.choices(inspect, size, disks, iso_uuid, images),
                "fingerprint": model.fingerprint(inspect)}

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

    def start(self, client_id: str, body: dict[str, Any], owner: Any = None) -> dict[str, Any]:
        """owner - пользователь программы: образ установки читается от его имени."""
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
        elif action == "agent_enter":
            if body.get("confirm") is not True:
                raise Invalid("Вход в режим обслуживания нужно подтвердить")
            if body.get("method", "") not in ("", "kexec", "grub"):
                raise Invalid("Неизвестный способ входа")
            if self.agents.get(iid) is not None:
                raise Invalid("Хост уже в режиме обслуживания")
        elif action == "agent_leave":
            if self.agents.get(iid) is None:
                raise Invalid("Хост не в режиме обслуживания")
        elif action == "install":
            iso_info = self._check_install(iid, body, owner)
        if action in ("install", "install_cleanup") and self.agents.get(iid) is not None:
            raise Invalid("Хост в режиме обслуживания: установка запускается из системы")
        if action not in ("agent_enter", "agent_leave") and self.agents.moving(iid):
            raise Busy("Хост перезагружается (режим обслуживания)")
        run = _Run(client_id, run_id, iid, action, device, body)
        if action == "install":
            run.iso, run.owner = iso_info, owner
        with self._lock:
            if run_id in self._runs:
                raise Invalid("Запуск с таким номером уже идёт")
            if action not in READ_ACTIONS:
                holder = self._busy.get(iid)
                if holder is not None:
                    other = self._runs.get(holder)
                    if other is not None and other.action == "install":
                        raise Busy("На хосте уже идёт установка с образа (%s): откройте её окно или прервите"
                                   % (other.state.get("phase") or "запуск"))
                    raise Busy("С разметкой хоста уже работает другой запуск")
                if self._clone_busy(iid):
                    raise Busy("Хост занят клонированием разделов")
                self._busy[iid] = run_id
                # Новая установка заменяет прежнюю, которая только ждёт экран установщика (хост уже не занят ею).
                if action == "install":
                    for other in self._runs.values():
                        if other.iid == iid and other.action == "install" and other.state.get("state") == "rebooting":
                            other.abort.set()
            self._runs[run_id] = run
        run.thread = CtxThread(target=self._work, args=(run,), name="partitions", daemon=True)
        run.thread.start()
        return {"run_id": run_id, "iid": iid, "action": action}

    def cancel(self, run_id: str, client_id: str | None = None) -> bool:
        """Прервать анализ; очередь операций не прерывается: шаг разметки остановить посередине нельзя."""
        with self._lock:
            run = self._runs.get(run_id)
        if run is None or (client_id and run.client_id != client_id) or run.action not in CANCEL_ACTIONS:
            return False
        self._abort(run)
        return True

    def run_state(self, run_id: str, client_id: str | None = None) -> dict[str, Any]:
        with self._lock:
            run = self._runs.get(run_id)
        if run is None or (client_id and run.client_id != client_id):
            raise NotFound("Запуск не найден")
        return self._describe(run)

    @staticmethod
    def _describe(run: _Run) -> dict[str, Any]:
        return {"run_id": run.run_id, "iid": run.iid, "action": run.action, "state": dict(run.state),
                "steps": [dict(run.steps[i]) for i in sorted(run.steps)], "finished": run.finished,
                "install": dict(run.install), "reboot": run.body.get("reboot", True) is not False}

    def attach(self, client_id: str, body: dict[str, Any]) -> dict[str, Any]:
        """Окно установки снова открыто (или открыто в другой программе): идущая установка хоста переходит
        к нему, события запуска дальше получает оно, прервать её может тоже оно. Запуска нет, а экран
        установщика на хосте отвечает (установка закончилась у ядра, окно закрывали) - installer {address,
        port, password, remembered}: пароль знает ядро, если установку запускало оно, иначе пусто."""
        iid = body.get("iid")
        if not isinstance(iid, str) or not iid:
            raise Invalid("Нужен iid хоста")
        with self._lock:
            run = next((r for r in self._runs.values()
                        if r.iid == iid and r.action == "install" and r.finished is None and not r.abort.is_set()), None)
            if run is not None:
                run.client_id = client_id
                return {"run": self._describe(run)}
            remembered = dict(self._installers.get(iid) or {})
        installer = self._installer_screen(iid, remembered)
        return {"run": None, "installer": installer} if installer else {"run": None}

    def _installer_screen(self, iid: str, remembered: dict[str, Any]) -> dict[str, Any] | None:
        """Экран установщика хоста, если он отвечает: адрес прежней установки или адрес хоста из списка."""
        address = str(remembered.get("address") or "")
        if not address:
            try:
                address = self._device(iid).host
            except (Invalid, NotFound):
                return None
        port = int(remembered.get("port") or self.install_vnc_port)
        if not address or not self._rfb_answers(address, port, INSTALL_PROBE):
            return None
        return {"address": address, "port": port, "password": str(remembered.get("password") or ""),
                "remembered": bool(remembered)}

    @staticmethod
    def _rfb_answers(address: str, port: int, timeout: float) -> bool:
        """На порту отвечает сервер RFB."""
        try:
            with socket.create_connection((address, port), timeout=timeout) as sock:
                sock.settimeout(timeout)
                return sock.recv(12).startswith(b"RFB ")
        except OSError:
            return False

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
            connection = self._open(run)
            if run.action == "agent_enter":
                self._agent_enter(run, connection, result)
            elif run.action == "agent_leave":
                self._agent_leave(run, connection, result)
            elif run.action == "inspect":
                self._inspect(run, connection)
            elif run.action == "apply":
                self._apply(run, connection, result)
            elif run.action == "efi_inspect":
                self._efi_inspect(run, connection)
            elif run.action == "efi_apply":
                self._efi_apply(run, connection, result)
            elif run.action == "install_inspect":
                self._install_inspect(run, connection)
            elif run.action == "install":
                self._install(run, connection, result)
            elif run.action == "install_cleanup":
                self._install_cleanup(run, connection, result)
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

    def _connection(self, run: _Run, session: AgentSession | None = None) -> CloneConnection:
        connection = CloneConnection(run.device, self._connect_settings(), run.abort,
                                     login=session.login() if session is not None else None)
        run.connection = connection
        return connection.open()

    def _open(self, run: _Run) -> CloneConnection:
        """Соединение запуска: с хостом в режиме обслуживания - временным ключом агента. Агент не
        отвечает, а система отвечает (сторож агента вернул хост сам) - сеанс заканчивается."""
        session = self.agents.ready(run.iid) if run.action != "agent_enter" else None
        if session is None:
            return self._connection(run)
        try:
            return self._connection(run, session)
        except RemoteError as error:
            try:
                connection = self._connection(run)
            except RemoteError:
                raise error from None
            status = connection.run_script(["agent-status"], timeout=60)
            if status.get("agent"):
                raise error
            self._agent_gone(session, connection, "Хост вернулся в систему сам (агент долго был без связи)")
            return connection

    def _agent_gone(self, session: AgentSession, connection: CloneConnection, note: str) -> None:
        connection.run_quiet(["agent-cleanup", _encode({"op": session.op})], timeout=120)
        self.agents.drop(session, phase="Хост в системе", note=note)

    @staticmethod
    def _core_address(connection: CloneConnection) -> str:
        """Адрес ядра, с которого идёт соединение (маршрут агента к ядру)."""
        try:
            return str(connection.ssh.get_transport().sock.getsockname()[0])
        except Exception:  # noqa: BLE001 - без адреса хост берёт маршрут по умолчанию
            return ""

    def _agent_enter(self, run: _Run, connection: CloneConnection, result: dict[str, Any]) -> None:
        self._state(run, "preparing", "Проверка хоста")
        peer = self._core_address(connection)
        support = connection.run_script(["agent-support", _encode({"peer": peer})], timeout=120)
        install = run.body.get("install_kexec") is True
        method = str(run.body.get("method") or support.get("method") or ("kexec" if install else ""))
        if not support.get("ok") or not method:
            raise RemoteError(support.get("reason") or "Режим обслуживания на этом хосте недоступен")
        # kexec не сработал (хост загрузился обратно в систему) - второй заход через пункт GRUB:
        # перезагрузка через прошивку сбрасывает оборудование.
        methods = [method]
        if method == "kexec" and (support.get("grub") or {}).get("ok"):
            methods.append("grub")
        for attempt, current in enumerate(methods):
            last = attempt == len(methods) - 1
            back = self._agent_attempt(run, connection, result, current, peer, install and attempt == 0)
            if back is None:
                return
            connection, crash = back
            text = "Хост загрузился обратно в систему, а не в агент (%s)" % (
                "kexec" if current == "kexec" else "GRUB")
            if crash:
                text += "; сбой ядра агента: " + crash
            if last:
                raise RemoteError(text)
            result["notes"].append(text + ": повтор через пункт GRUB")

    def _agent_attempt(self, run: _Run, connection: CloneConnection, result: dict[str, Any], method: str,
                       peer: str, install: bool) -> tuple[CloneConnection, str] | None:
        """Один заход в агент; None - агент на связи, иначе (соединение с системой, сбой ядра агента)."""
        session = new_session(run.iid, "agent-" + uuid.uuid4().hex[:16], method)
        self.agents.put(session)
        entered = False
        try:
            self._state(run, "preparing", "Сборка образа агента")
            self.agents.update(session, phase="Сборка образа агента")
            port = run.device.port or self._connect_settings().ssh_port
            reply = connection.run_script(["agent-prepare", _encode({
                "op": session.op, "pubkey": session.public_key, "method": method, "port": port, "peer": peer,
                "install_kexec": install})], timeout=3600)
            network = reply.get("network") or {}
            session.boot_before = str(reply.get("boot_id") or "")
            result["notes"].append("Образ агента: %d МиБ, ядро %s, адрес %s" % (
                int(reply.get("size") or 0) // (1024 * 1024), reply.get("kernel") or "?", network.get("address") or "?"))
            self._state(run, "rebooting", "Вход в режим обслуживания")
            connection.run_script(["agent-enter", _encode({"op": session.op})], timeout=60)
            entered = True
            self.agents.update(session, state="rebooting", address=str(network.get("address") or ""),
                               phase="Перезапуск в агент (%s)" % ("kexec" if method == "kexec" else "GRUB"))
        except Exception as error:
            if not entered:
                connection.run_quiet(["agent-cleanup", _encode({"op": session.op})], timeout=120)
            self.agents.drop(session, state="failed", error=str(error) or type(error).__name__)
            raise
        connection.close()
        try:
            fresh = self._wait_host(run, session, agent=True)
        except _BackInSystem as back:
            reply = back.connection.run_quiet(["agent-cleanup", _encode({"op": session.op})], timeout=120) or {}
            crash = str((reply or {}).get("crash") or "") if isinstance(reply, dict) else ""
            self.agents.drop(session, state="failed", error="Хост загрузился обратно в систему")
            return back.connection, crash
        if fresh is None:
            message = ("Хост не вышел на связь в режиме обслуживания за %d мин: без связи он сам вернётся в систему"
                       " через 30 мин (или после выключения питания)" % (AGENT_WINDOW // 60))
            self.agents.drop(session, state="failed", error=message)
            raise RemoteError(message)
        self.agents.update(session, state="ready", since=time.time(), phase="Агент на связи")
        self._inspect(run, fresh, "Анализ разметки")
        return None

    def _agent_leave(self, run: _Run, connection: CloneConnection, result: dict[str, Any]) -> None:
        session = self.agents.get(run.iid)
        if session is None:
            result["notes"].append("Хост уже в системе")
            self._inspect(run, connection, "Анализ разметки")
            return
        self._state(run, "rebooting", "Возврат в систему")
        self.agents.update(session, state="leaving", phase="Перезагрузка в систему")
        connection.run_script(["agent-leave"], timeout=60)
        connection.close()
        fresh = self._wait_host(run, session, agent=False)
        if fresh is None:
            message = "Хост не вернулся в систему за %d мин" % (AGENT_WINDOW // 60)
            self.agents.drop(session, state="failed", error=message)
            raise RemoteError(message)
        self._agent_gone(session, fresh, "")
        self._inspect(run, fresh, "Анализ разметки")

    def _wait_host(self, run: _Run, session: AgentSession, agent: bool) -> CloneConnection | None:
        """Ждать агента операции (agent) или систему после него; соединение или None (не дождались).
        Хост загрузился в систему с новым boot_id вместо агента - _BackInSystem."""
        deadline = time.monotonic() + AGENT_WINDOW
        if run.abort.wait(AGENT_POLL):
            raise Aborted()
        while time.monotonic() < deadline:
            connection = None
            try:
                connection = self._connection(run, session if agent else None)
                status = connection.run_script(["agent-status"], timeout=60)
                mark = status.get("agent") or {}
                if agent and mark.get("op") == session.op:
                    session.boot_id = str(status.get("boot_id") or "")
                    return connection
                if not agent and not mark:
                    return connection
            except (RemoteError, Aborted):
                if run.abort.is_set():
                    raise Aborted() from None
            if agent and connection is not None:
                connection.close()
                connection = None
            if agent:
                # Ключ агента не подошёл: хост мог загрузиться обратно в систему (сбой ядра агента).
                try:
                    connection = self._connection(run)
                    status = connection.run_script(["agent-status"], timeout=60)
                    booted = str(status.get("boot_id") or "")
                    if not status.get("agent") and booted and session.boot_before and booted != session.boot_before:
                        raise _BackInSystem(connection)
                except (RemoteError, Aborted):
                    if run.abort.is_set():
                        raise Aborted() from None
            if connection is not None:
                connection.close()
            self._state(run, "rebooting", "Ожидание хоста" if agent else "Ожидание системы")
            if run.abort.wait(AGENT_POLL):
                raise Aborted()
        return None

    def _inspect(self, run: _Run, connection: CloneConnection, phase: str = "Анализ разметки") -> dict[str, Any]:
        self._state(run, "inspecting", phase)
        data = connection.run_script(["inspect"], timeout=600)
        data.pop("stale_keys", None)
        self.remember(run.iid, data)
        if self.agents.get(run.iid) is None:
            self.inspected(run.iid, data)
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

    # ------------------------------------------------------------------ установка с образа: запуск

    def _check_install(self, iid: str, body: dict[str, Any], owner: Any) -> Any:
        if body.get("confirm") is not True:
            raise Invalid("Установку нужно подтвердить")
        if body.get("lang", "ru_RU") not in install_iso.LANGS:
            raise Invalid("Неизвестный язык установщика")
        if not install_iso.PASSWORD_RE.match(str(body.get("password") or "")):
            raise Invalid("Пароль VNC - от 6 до 8 латинских букв и цифр")
        if not isinstance(body.get("reboot", True), bool) or not isinstance(body.get("ram", False), bool):
            raise Invalid("reboot и ram - да или нет")
        info = self._image_for(iid, body)
        if info is None:
            try:
                info = install_iso.read_iso(body.get("iso"), owner)
            except install_iso.IsoError as error:
                raise Invalid(str(error)) from None
        if info.error:
            raise Invalid(info.error)
        if body.get("ram") and not info.live_size:
            raise Invalid("Загрузка в память - только у живого образа (root=live:)")
        inspect = self.inspection(iid)
        if body.get("fingerprint") != model.fingerprint(inspect):
            raise Stale("Разметка хоста обновилась: выберите место для образа заново", [iid])
        try:
            install_plan.resolve(inspect, body.get("target"), info.size, info.uuid, self._images_of(iid))
        except model.ModelError as error:
            raise Invalid(str(error)) from None
        return info

    def _images_of(self, iid: str) -> dict[str, Any]:
        with self._lock:
            return dict(self._images.get(iid) or {})

    def _image_for(self, iid: str, body: dict[str, Any]) -> Any:
        """Место written с образом, найденным на хосте: сведения образа с раздела (файл ISO не нужен);
        None - место не такое, образ читается из файла."""
        key = (body.get("target") or {}).get("key") if isinstance(body.get("target"), dict) else None
        if not isinstance(key, str) or not key.startswith("written:"):
            return None
        image = self._images_of(iid).get(key[len("written:"):])
        if image is None and not body.get("iso"):
            raise Invalid("Образ в разделе %s не найден: проверьте хост заново" % key[len("written:"):])
        return image

    def _scan_images(self, run: _Run, connection: CloneConnection) -> list[dict[str, Any]]:
        """Образы, записанные в разделы хоста раньше: ядро запоминает их сведения для мест written."""
        try:
            reply = connection.run_script(["install-images", _encode({})], timeout=180)
        except RemoteError as error:
            log.warning("Образы на разделах хоста %s не прочитаны: %s", run.iid, error)
            reply = {}
        found = {}
        for item in reply.get("images") or []:
            if isinstance(item, dict) and item.get("device"):
                found[str(item["device"])] = install_iso.partition_image(item)
        with self._lock:
            self._images[run.iid] = found
        return [{"device": device, "label": info.label, "uuid": info.uuid, "size": info.size,
                 "live_size": info.live_size, "error": info.error,
                 "installer": info.installer.title if info.installer else ""} for device, info in found.items()]

    def _install_event(self, run: _Run, stage: str, **data: Any) -> None:
        run.install = {**run.install, "stage": stage, **data}
        self._event(run, "partitions.install", {"stage": stage, **data})

    def _install_support(self, run: _Run, connection: CloneConnection, images: bool = True) -> dict[str, Any]:
        support = connection.run_script(["install-support", _encode({"peer": self._core_address(connection)})],
                                        timeout=120)
        if images:
            support["images"] = self._scan_images(run, connection)
        self._event(run, "partitions.install_support", {"support": support})
        return support

    def _install_inspect(self, run: _Run, connection: CloneConnection) -> None:
        self._inspect(run, connection, "Анализ разметки")
        self._state(run, "inspecting", "Проверка хоста")
        self._install_support(run, connection)

    def _install_cleanup(self, run: _Run, connection: CloneConnection, result: dict[str, Any]) -> None:
        self._state(run, "applying", "Уборка пункта установщика")
        reply = connection.run_script(["install-cleanup", _encode({})], timeout=120)
        removed = reply.get("removed") or []
        result["notes"].append("Убрано: " + ", ".join(removed) if removed else "Пункта установщика на хосте нет")
        self._install_support(run, connection)

    def _install(self, run: _Run, connection: CloneConnection, result: dict[str, Any]) -> None:
        info, body = run.iso, run.body
        fresh = self._inspect(run, connection, "Проверка разметки")
        if model.fingerprint(fresh) != body.get("fingerprint"):
            raise Stale("Разметка хоста изменилась после анализа: выберите место для образа заново", [run.iid])
        if (fresh.get("busy") or {}).get("snapshots"):
            raise RemoteError("На хосте идёт операция «Снимков ФС»")
        try:
            target = install_plan.resolve(fresh, body["target"], info.size, info.uuid, self._images_of(run.iid))
        except model.ModelError as error:
            raise RemoteError(str(error)) from None
        self._state(run, "preparing", "Проверка хоста")
        support = self._install_support(run, connection, images=False)
        if not support.get("ok"):
            raise RemoteError(support.get("reason") or "Установку на этом хосте не запустить")
        installer = info.installer
        need = installer.kernel_size + installer.initrd_size + 32 * 1024 * 1024
        if int(support.get("boot_free") or 0) < need:
            raise RemoteError("В /boot хоста мало места для ядра установщика: нужно %d МиБ" % (need // (1024 * 1024)))
        ram = bool(body.get("ram"))
        if ram and int(support.get("memory") or 0) < info.live_size + INSTALL_RAM_SPARE:
            raise RemoteError("Памяти хоста мало для образа в памяти: нужно %d МиБ"
                              % ((info.live_size + INSTALL_RAM_SPARE) // (1024 * 1024)))
        password = str(body["password"])
        try:
            args = install_iso.installer_args(installer.args, body.get("lang", "ru_RU"), password,
                                              support.get("network") or {}, str(support.get("hostname") or ""), ram)
        except install_iso.IsoError as error:
            raise RemoteError(str(error)) from None
        op = "install-" + uuid.uuid4().hex[:16]
        connection.run_script(["lease", op, str(LEASE_TTL)], timeout=60)
        try:
            device = target["device"]
            if target["kind"] in ("free", "shrink"):
                self._state(run, "applying", "Раздел для образа")
                created: dict[str, Any] = {"done": [], "notes": [], "error": ""}
                if target.get("unmount"):
                    self._state(run, "applying", "Отключение %s" % target["unmount"])
                    reply = connection.run_script(["part-unmount", _encode({"device": target["unmount"], "force": True})],
                                                  timeout=300)
                    result["notes"].extend(reply.get("notes") or [])
                try:
                    self._steps(run, connection, ["part-apply", _encode({"op": op, "steps": target["steps"]})], created)
                finally:
                    if target.get("unmount"):
                        try:
                            connection.run_script(["part-mount", _encode({"device": target["unmount"]})], timeout=300)
                            result["notes"].append("Раздел %s подключён обратно" % target["unmount"])
                        except RemoteError as error:
                            result["notes"].append("Раздел %s не подключён обратно: %s" % (target["unmount"], error))
                if created["error"]:
                    raise RemoteError("Раздел для образа не создан: " + created["error"])
                after = self._inspect(run, connection, "Анализ разметки")
                device = next((p["path"] for d in after.get("disks") or [] if d["path"] == target["disk"]
                               for p in d.get("partitions") or [] if int(p.get("start") or 0) == target["start"]), "")
                if not device:
                    raise RemoteError("Новый раздел для образа не найден на хосте")
                if target["kind"] == "shrink":
                    result["notes"].append("Раздел %s уменьшен" % target["device"])
                result["notes"].append("Создан раздел %s для образа" % device)
            if target["kind"] == "written":
                result["notes"].append("Образ %s уже в разделе %s: запись пропущена" % (info.label or info.name, device))
            else:
                self._write_iso(run, connection, op, device, info)
                result["notes"].append("Образ %s записан в %s" % (info.name, device))
            self._state(run, "applying", "Пункт загрузки установщика")
            reply = connection.run_script(["install-boot", _encode({
                "op": op, "device": device, "uuid": info.uuid, "kernel": installer.kernel,
                "initrd": installer.initrd, "args": args, "ram": ram})], timeout=900)
            result["notes"].append("Пункт загрузки установщика: %s" % (reply.get("entry") or "готов"))
        finally:
            connection.run_quiet(["unlease", op], timeout=60)
        network = support.get("network") or {}
        vnc = {"address": str(network.get("address") or ""), "port": self.install_vnc_port, "password": password}
        result["vnc"] = vnc
        with self._lock:
            self._installers[run.iid] = dict(vnc)
        if body.get("reboot", True) is False:
            self._install_event(run, "ready", **vnc)
            result["notes"].append("Установщик загрузится при следующей перезагрузке хоста")
            return
        self._state(run, "rebooting", "Перезагрузка в установщик")
        connection.run_script(["reboot"], timeout=60)
        connection.close()
        self._install_event(run, "rebooting", **vnc)
        # С диском хоста запуск больше не работает: ожидание экрана хост не занимает (новый запуск, уборка
        # пункта или редактор разделов после возврата хоста в систему не получают «уже работает другой запуск»).
        with self._lock:
            if self._busy.get(run.iid) == run.run_id:
                self._busy.pop(run.iid, None)
        if not self._wait_vnc(run, vnc["address"]):
            raise RemoteError("Установщик не открыл VNC за %d мин: посмотрите экран хоста" % (self.install_window // 60))
        self._install_event(run, "vnc", **vnc)
        result["notes"].append("Экран установки: %s:%d" % (vnc["address"], vnc["port"]))

    def _write_iso(self, run: _Run, connection: CloneConnection, op: str, device: str, info: Any) -> None:
        """Образ потоком в раздел; SHA-256 потока ядра сверяется с тем, что записал хост."""
        self._state(run, "applying", "Запись образа")
        try:
            with session_user.as_user(run.owner):
                handle = open(info.path, "rb")
        except OSError as error:
            raise RemoteError(f"Файл образа не открыт: {error}") from None
        digest = hashlib.sha256()
        total = info.size
        channel = connection.channel(["install-write", _encode({"op": op, "device": device, "size": total})],
                                     name="install")
        try:
            reply = self._pump_iso(run, channel, handle, digest, total)
        except Aborted:
            raise
        except Exception:
            if run.abort.is_set():
                raise Aborted() from None
            raise
        finally:
            handle.close()
            channel.close()
        self._install_event(run, "write", done=total, total=total)
        if reply.get("sha256") != digest.hexdigest() or int(reply.get("bytes") or 0) != total:
            raise RemoteError("Записанный образ не совпал с файлом (SHA-256): повторите запись")
        if reply.get("fstype") != "iso9660":
            raise RemoteError("Раздел с записанным образом не читается как ISO 9660")

    def _pump_iso(self, run: _Run, channel: Any, handle: Any, digest: Any, total: int) -> dict[str, Any]:
        """Отдавать файл в канал install-write, пока окно канала принимает; ответ хоста после выхода."""
        read = 0
        channel.start()
        self._install_event(run, "write", done=0, total=total)
        last = time.monotonic()
        progress = last
        closing = False
        while True:
            if run.abort.is_set():
                raise Aborted()
            moved = channel.poll()
            if moved:
                progress = time.monotonic()
            while not closing and channel.pending_bytes < WINDOW:
                data = handle.read(INSTALL_READ)
                if not data:
                    if read != total:
                        raise RemoteError("Файл образа изменился во время записи")
                    closing = True
                    channel.finish_input()
                    break
                digest.update(data)
                read += len(data)
                channel.queue(data)
            if channel.pump_send():
                moved = True
                progress = time.monotonic()
            if channel.exited():
                break
            now = time.monotonic()
            if channel.pending_bytes and now - progress >= self.install_stall:
                raise RemoteError("Хост перестал принимать образ (%d с без данных): связь потеряна" % self.install_stall)
            if now - last >= 0.5:
                last = now
                self._install_event(run, "write", done=channel.sent, total=total)
            if not moved:
                time.sleep(0.01)
        return channel.result()

    def _wait_vnc(self, run: _Run, address: str) -> bool:
        """Ждать, пока на порту VNC установщика ответит сервер RFB."""
        deadline = time.monotonic() + self.install_window
        if run.abort.wait(self.install_poll):
            raise Aborted()
        while time.monotonic() < deadline:
            if self._rfb_answers(address, self.install_vnc_port, 5):
                return True
            self._state(run, "rebooting", "Ожидание установщика")
            if run.abort.wait(self.install_poll):
                raise Aborted()
        return False
