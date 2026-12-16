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
- partitions.install {stage, done, total, address, port, source} - ход установки: write (запись
  образа), ready (пункт загрузки готов, хост не перезагружался), rebooting, vnc (экран установщика
  отвечает);
- partitions.note {text} - итог этапа установки, сразу по его завершении (те же строки - в notes итога);
- partitions.finished {action, ok, error, done, notes, stale, vnc?} - итог (последним).
Без client_id и run_id: partitions.agent {iid, state, phase, method, address, since, error, note} -
состояние режима обслуживания хоста (agent.py).
"""

from __future__ import annotations

import base64
import hashlib
import ipaddress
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
from core import session_user
from core.setup import recovery_image, recovery_keys
from protocol.recovery import ISO_PERCENT, SCREEN_PORT, SCREEN_SOURCE, RecoveryTarget
from core.errors import Busy, Invalid, NotFound
from core.hosts.clone.remote import WINDOW, Aborted, CloneConnection, ConnectSettings, RemoteError
from core.hosts.clone.service import Stale
from core.hosts.partitions import efi, model
from core.hosts.partitions.recovery import (RecoveryLink, RecoveryOffline, install_screen_files, local_address,
                                           screen_status)
from core.storage.tooldata import HostData
from core.hosts.install import iso as install_iso
from core.hosts.install import plan as install_plan
from core.hosts.partitions.agent import AGENT_POLL, AGENT_WINDOW, AgentSession, AgentSessions, new_session

log = logging.getLogger(__name__)

ACTIONS = ("inspect", "apply", "mount", "unmount", "efi_inspect", "efi_apply", "agent_enter", "agent_leave",
           "install_inspect", "install", "install_cleanup", "recovery_status", "recovery_install",
           "recovery_remove", "recovery_rollback", "recovery_pair", "recovery_connect", "recovery_iso")
# Действия только для чтения: не занимают хост и прерываются вместе с окном.
READ_ACTIONS = ("inspect", "efi_inspect", "install_inspect")
# Окно может прервать и установку: запись образа (раздел остаётся с частью образа, пункта загрузки
# ещё нет) и ожидание установщика (хост уже перезагружен).
CANCEL_ACTIONS = READ_ACTIONS + ("install",)
# Установщик с образа: ожидание его экрана VNC после перезагрузки (живая система с образа на диске
# грузится несколько минут). Экран установщика - TLS на SCREEN_PORT (ключ хоста - install_screen_key).
INSTALL_WINDOW = 20 * 60
INSTALL_POLL = 5.0
INSTALL_READ = 1024 * 1024
# Запись образа: столько секунд хост не принимает данные (окно канала не открывается) - связь считается
# потерянной, запуск освобождает хост (иначе он ждал бы мёртвое соединение бесконечно).
INSTALL_STALL = 120
# Загрузка живого образа в память: память хоста сверх корня образа (установщик и его программы).
INSTALL_RAM_SPARE = 2 * 1024 ** 3
# Прямая загрузка ISO (без экрана dno-tool): после передачи образа Recovery ждём столько секунд, прежде чем
# считать запуск сделанным (dracut ещё дочитывает последние блоки).
DIRECT_SETTLE = 15
# iid ручного сеанса Recovery: префикс и boot_id загрузки.
MANUAL_PREFIX = "recovery-"
INSPECT_TTL = 30 * 60
RUN_ID_RE = re.compile(r"^[0-9A-Za-z][0-9A-Za-z._-]{0,63}$")
# Замок хоста на время очереди: операции с большими разделами (проверка, перемещение) идут часами.
LEASE_TTL = 24 * 3600
# Как часто ожидание Recovery проверяет, не загрузилась ли вместо него система (с).
RECOVERY_SYSTEM_CHECK = 20

LABELS = {**{a: "DNO Recovery" for a in ACTIONS if a.startswith("recovery_")},
          "inspect": "Анализ разметки", "apply": "Применение операций", "mount": "Подключение раздела",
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
    recovery: RecoveryLink | None = None
    thread: threading.Thread | None = None
    state: dict[str, Any] = field(default_factory=dict)
    steps: dict[int, dict[str, Any]] = field(default_factory=dict)
    finished: dict[str, Any] | None = None
    # Установка: образ (install_iso.IsoInfo) и пользователь программы, от имени которого он читается.
    iso: Any = None
    owner: Any = None
    # Последнее событие установки (этап, ход записи, экран VNC): окно, подключившееся к запуску позже, видит его.
    install: dict[str, Any] = field(default_factory=dict)
    # Итоги этапов установки (partitions.note) для окна, подключившегося позже.
    notes: list[str] = field(default_factory=list)
    # Итог запуска для того, кто его начал не из окна (консоль Recovery); вызывается после partitions.finished.
    on_finish: Callable[[dict[str, Any]], None] | None = None
    # Запуск ждёт release_deferred: консоль Recovery сначала получает ответ, потом канал занимает запуск.
    released: threading.Event = field(default_factory=threading.Event)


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
        # Экран установщика последней установки хоста {address, port, source}: окно, открытое после
        # конца запуска, подключается к нему туннелем ядра.
        self._installers: dict[str, dict[str, Any]] = {}
        # Образы, записанные в разделы хоста раньше (install-images при проверке хоста): раздел -> IsoInfo.
        self._images: dict[str, dict[str, Any]] = {}
        self.agents = AgentSessions(publish, self._forget_recovery)
        self._recovery_data: HostData | None = None
        # Постоянный слушатель ядра (recovery_server.RecoveryListener): Recovery, запущенный вручную,
        # подключается сам. Задаёт runtime; у tenant - слушатель системного runtime.
        self.recovery_listener: Any = None
        # Хосты ручных сеансов Recovery (iid MANUAL_PREFIX + boot_id): их нет в списке хостов.
        self._manual_hosts: dict[str, dict[str, Any]] = {}
        # Анализ хоста в системе передаётся клонированию: «Восстановить из образа» строит план и запуск
        # клонирования по разметке, которую видит окно (анализ из агента не передаётся: клонирование
        # хосты в режиме обслуживания не берёт).
        self.inspected: Callable[[str, dict[str, Any]], None] = lambda _iid, _data: None
        # Хранилище образов и клонирование для запросов консоли Recovery (задаёт runtime).
        self.clone: Any = None
        self.image_store: Any = None
        from core.hosts.partitions.console_requests import ConsoleRequests

        self.console = ConsoleRequests(self)
        # Установка с образа: срок ожидания и порт VNC установщика (тесты подставляют свои).
        self.install_window = INSTALL_WINDOW
        self.install_poll = INSTALL_POLL
        self.install_stall = INSTALL_STALL
        self.reboot_check = 1.0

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

    @property
    def reservation_lock(self) -> threading.Lock:
        return self._lock

    def available_recovery(self, iid: str) -> Any:
        """Вызывается под reservation_lock при резервировании хоста клонированием."""
        return None if iid in self._busy else self.agents.ready(iid)

    def busy(self, iid: str) -> bool:
        """Хост занят запуском редактора или в режиме обслуживания (клонирование его не берёт)."""
        with self._lock:
            if iid in self._busy:
                return True
        return self.agents.get(iid) is not None

    def agent_items(self) -> dict[str, Any]:
        listener = self.recovery_listener
        from core.hosts.partitions.recovery_server import console_password

        return {"items": self.agents.items(), "listener": listener.status() if listener is not None else None,
                "console_password": bool(console_password(self._settings()))}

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
            return Device.from_host(self.manual_host(iid) or self._hosts(iid))
        except Exception:  # noqa: BLE001 - хоста нет в списке
            raise NotFound(f"Хост не найден: {iid}") from None

    def start(self, client_id: str, body: dict[str, Any], owner: Any = None, *,
              on_finish: Callable[[dict[str, Any]], None] | None = None, defer: bool = False) -> dict[str, Any]:
        """owner - пользователь программы: образ установки читается от его имени. defer - работа начнётся после
        release_deferred(run_id)."""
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
        elif action.startswith("recovery_"):
            if action not in ("recovery_status", "recovery_connect") and body.get("confirm") is not True:
                raise Invalid("Подтвердите действие Recovery")
            self._settle_waiting(iid)
            if action in ("recovery_connect", "recovery_pair"):
                self._cancel_leave(iid)
            active = self.agents.ready(iid)
            if action == "recovery_iso":
                if not active or not active.link:
                    raise Invalid("Для запуска ISO войдите в DNO Recovery")
            elif session := self.agents.get(iid):
                if action != "recovery_pair" or not session.link or session.state != "waiting":
                    raise Invalid("Хост уже в режиме обслуживания")
            path = body.get("path")
            target = body.get("esp_partuuid")
            boot_only = body.get("boot_only", False)
            if not isinstance(boot_only, bool) or (boot_only and not target):
                raise Invalid("Для исправления загрузки нужен проверенный раздел EFI")
            if target is not None and (action != "recovery_install" or path is not None
                                       or not isinstance(target, str) or not target.strip()):
                raise Invalid("Выбранный ESP нужен только для установки штатного образа")
            if action == "recovery_iso" or (action == "recovery_install" and path is not None):
                if not isinstance(path, str) or not path.strip():
                    raise Invalid("Нужен путь к образу")
        elif action == "agent_enter":
            if body.get("confirm") is not True:
                raise Invalid("Вход в режим обслуживания нужно подтвердить")
            if body.get("method", "") not in ("", "kexec", "grub", "recovery"):
                raise Invalid("Неизвестный способ входа")
            self._settle_waiting(iid)
            if self.agents.get(iid) is not None:
                raise Invalid("Хост уже в режиме обслуживания")
        elif action == "agent_leave":
            if self.agents.get(iid) is None:
                raise Invalid("Хост не в режиме обслуживания")
        if action in ("install", "install_cleanup") and (session := self.agents.get(iid)) is not None:
            # Установка через DNO Recovery идёт и из уже открытого сеанса Recovery.
            recovery = action == "install" and body.get("via") == "recovery"
            if not recovery or session.method != "recovery" or not session.link:
                raise Invalid("Хост в режиме обслуживания: установка запускается из системы"
                              + ("" if not recovery else " или из сеанса DNO Recovery"))
        if action == "install":
            iso_info = self._check_install(iid, body, owner)
        if action not in ("agent_enter", "agent_leave") and self.agents.moving(iid):
            raise Busy("Хост перезагружается (режим обслуживания)")
        session = self.agents.get(iid)
        if session and session.state == "waiting" and action != "recovery_pair":
            raise Busy("Нет связи с Recovery. Дождитесь ответа или подключитесь заново через F3")
        run = _Run(client_id, run_id, iid, action, device, body)
        run.owner = owner
        run.on_finish = on_finish
        if not defer:
            run.released.set()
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

    def release_deferred(self, run_id: str) -> None:
        with self._lock:
            run = self._runs.get(run_id)
        if run is not None:
            run.released.set()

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
                "install": dict(run.install), "notes": list(run.notes), "reboot": run.body.get("reboot", True) is not False}

    def attach(self, client_id: str, body: dict[str, Any]) -> dict[str, Any]:
        """Окно установки снова открыто (или открыто в другой программе): идущая установка хоста переходит
        к нему, события запуска дальше получает оно, прервать её может тоже оно. Запуска нет, а экран
        установщика на хосте отвечает (установка закончилась у ядра, окно закрывали) - installer {address,
        port, source, remembered}: экран открывается туннелем ядра (source=recovery), пароля нет."""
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
        # Оба способа установки дают один экран: TLS на SCREEN_PORT, открывается туннелем ядра.
        if not address or not self._screen_ready(address, iid):
            return None
        return {"address": address, "port": SCREEN_PORT, "source": SCREEN_SOURCE, "remembered": bool(remembered)}

    @staticmethod
    def _screen_ready(address: str, iid: str) -> bool:
        """Экран установщика хоста отвечает приветствием RFB внутри TLS (сертификат Recovery или установщика)."""
        return not screen_status(address, iid)

    def client_gone(self, client_id: str) -> None:
        """Поток событий окна закрыт: анализ прекращается, операции с разметкой доходят до конца."""
        with self._lock:
            runs = [run for run in self._runs.values() if run.client_id == client_id and run.action in READ_ACTIONS]
        for run in runs:
            self._abort(run)

    def stop(self, timeout: float = 10.0) -> None:
        for item in self.agents.items():
            session = self.agents.get(item["iid"])
            if session and session.link:
                if session.state == "ready":
                    self._save_recovery(session, force=True)
                session.link.shutdown()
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

    def _state(self, run: _Run, state: str, phase: str, percent: int | None = None,
               done: int | None = None, total: int | None = None) -> None:
        run.state = {"state": state, "phase": phase}
        if percent is not None:
            run.state[ISO_PERCENT] = percent
        if total:
            run.state.update(done=done or 0, total=total)
        self._event(run, "partitions.state", run.state)

    def _step(self, run: _Run, index: int, state: str, text: str) -> None:
        run.steps[index] = {"index": index, "state": state, "text": text}
        self._event(run, "partitions.step", run.steps[index])

    def _note(self, run: _Run, result: dict[str, Any], text: str) -> None:
        """Итог этапа: в журнал окна сразу (partitions.note) и в notes итога."""
        result["notes"].append(text)
        run.notes.append(text)
        self._event(run, "partitions.note", {"text": text})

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
            while not run.released.wait(0.5):
                if run.abort.is_set():
                    raise Aborted()
            self._state(run, "connecting", "Подключение")
            if run.action in ("recovery_connect", "recovery_pair"):
                self._recovery_enter(run, None, result)
                result["ok"] = True
                return
            connection = self._open(run)
            if run.action.startswith("recovery_"):
                self._recovery(run, connection, result)
            elif run.action == "agent_enter" and run.body.get("method") == "recovery":
                self._recovery_enter(run, connection, result)
            elif run.action == "agent_enter":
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
            elif run.action == "install" and run.body.get("via") == "recovery":
                self._install_recovery(run, connection, result)
            elif run.action == "install":
                self._install(run, connection, result)
            elif run.action == "install_cleanup":
                self._install_cleanup(run, connection, result)
            else:
                self._mount(run, connection, result)
            result["ok"] = not result["error"]
        except Aborted:
            result["error"] = "Прервано"
        except RecoveryOffline as error:
            result["error"] = str(error)
            session = self.agents.get(run.iid)
            if (session and session.state == "ready" and run.recovery is not None
                    and session.link is run.recovery and not run.recovery.closed):
                self.agents.update(session, state="waiting", phase=str(error))
                run.recovery.wake_watch.set()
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
            if run.on_finish is not None:
                try:
                    run.on_finish(result)
                except Exception:  # noqa: BLE001 - итог для консоли не должен ронять поток запуска
                    log.exception("Итог запуска %s для консоли Recovery", run.run_id)

    def _connection(self, run: _Run, session: AgentSession | None = None) -> CloneConnection:
        connection = CloneConnection(run.device, self._connect_settings(), run.abort,
                                     login=session.login() if session is not None else None)
        run.connection = connection
        return connection.open()

    def _open(self, run: _Run) -> CloneConnection:
        """Соединение запуска: с хостом в режиме обслуживания - временным ключом агента. Агент не
        отвечает, а система отвечает (сторож агента вернул хост сам) - сеанс заканчивается."""
        session = self.agents.get(run.iid) if run.action != "agent_enter" else None
        if session and session.state != "ready":
            raise RemoteError("Дождитесь подключения Recovery или завершения перехода")
        if session and session.link:
            run.recovery = session.link
            return session.link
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
        if not session.link:
            connection.run_quiet(["agent-cleanup", _encode({"op": session.op})], timeout=120)
        self.agents.drop(session, phase="Хост в системе", note=note)

    def restore_recovery(self, data: HostData) -> None:
        """После запуска ядра ждём только ранее подтверждённые хосты этого профиля."""
        self._recovery_data = data
        try:
            hosts = data.by_key("resume")
        except Exception:
            log.warning("Не удалось прочитать список сеансов Recovery")
            return
        for iid in hosts:
            try:
                device = self._device(iid)
                session = AgentSession(iid, uuid.uuid4().hex, "recovery", state="rebooting",
                                       phase="Восстановление связи с Recovery")
                session.link, session.boot_id = RecoveryLink.resume(
                    data.get_secret(iid, "resume"), session.op, current_host=device.host,
                    shared=self._shared_listener())
                session.boot_before = session.link.boot_before
                session.link.locate = self._locator(iid)
                if not session.boot_id:
                    session.phase = "Ожидание запуска Recovery на " + device.host
            except Exception:
                self._forget_recovery(iid)
                continue
            self.agents.put(session)
            CtxThread(target=self._resume_recovery, args=(session,), name="recovery-resume", daemon=True).start()

    def _resume_recovery(self, session: AgentSession) -> None:
        link = session.link
        try:
            timeout = 45 if session.boot_id else max(1, int(600 - (time.time() - link.started)))
            try:
                device = self._device(session.iid)
            except (NotFound, Invalid):
                device = None
            status = self._await_recovery(session, device, timeout, threading.Event())
        except RemoteError as error:
            if not link.closed:
                self.agents.drop(session, state="failed", error=str(error))
            return
        if link.closed:
            return
        agent = status.get("agent")
        if (not status.get("boot_id") or (session.boot_id and status["boot_id"] != session.boot_id)
                or not isinstance(agent, dict) or agent.get("method") != "recovery"):
            self.agents.drop(session, state="failed", error="Хост уже сменил сеанс Recovery")
            return
        session.boot_id = status["boot_id"]
        self._recovery_ready(session)

    def _locator(self, iid: str) -> Callable[[], str]:
        return lambda: self._device(iid).host

    def _await_recovery(self, session: AgentSession, device: Any, timeout: float,
                        abort: threading.Event) -> dict[str, Any]:
        """Ответ Recovery на agent-status. Пока его нет, раз в RECOVERY_SYSTEM_CHECK с проверяется, не загрузилась
        ли вместо Recovery система (SSH отвечает с новым boot_id): тогда ждать нечего, сеанс заканчивается."""
        link = session.link
        deadline = time.monotonic() + timeout
        while True:
            left = deadline - time.monotonic()
            try:
                return link.run_script(["agent-status"], timeout=max(1, min(left, RECOVERY_SYSTEM_CHECK)))
            except RecoveryOffline:
                if link.closed or abort.is_set() or deadline - time.monotonic() <= 0:
                    raise
            if self._booted_system(session, device, abort):
                message = "Хост загрузился в систему, а не в DNO Recovery"
                self.agents.drop(session, phase="Хост в системе", note=message)
                raise RemoteError(message)

    def _booted_system(self, session: AgentSession, device: Any, abort: threading.Event) -> bool:
        """Recovery не запускает sshd: ответ SSH с другим boot_id (не прежней системы и не самого Recovery)
        означает обычную систему."""
        known = {value for value in (session.boot_before, session.boot_id) if value}
        if not known or device is None or session.link is None:
            return False
        connection = CloneConnection(device, self._connect_settings(), abort)
        try:
            status = connection.open().run_script(["agent-status"], timeout=20)
        except (RemoteError, Aborted, OSError):
            return False
        finally:
            connection.close()
        booted = str(status.get("boot_id") or "")
        # Адрес мог перейти к другой машине: её ответ не говорит о хосте ничего.
        machine = str(status.get("machine_id") or "")
        # Без machine_id до входа (вход с консоли хоста) сверять не с чем: остаётся ключ хоста SSH.
        if not machine or (session.link.machine_before and machine != session.link.machine_before):
            return False
        return bool(booted) and booted not in known and not status.get("agent")

    def _cancel_leave(self, iid: str) -> None:
        """Подключение к Recovery во время возврата в систему: хост остался в Recovery (или загружен в него
        снова), ожидание системы прерывается, прежний сеанс заканчивается, и вход идёт заново."""
        session = self.agents.get(iid)
        if session is None or session.method != "recovery" or session.state != "leaving":
            return
        with self._lock:
            leaving = [run for run in self._runs.values() if run.iid == iid and run.action == "agent_leave"]
        for run in leaving:
            self._abort(run)
        for run in leaving:
            if run.thread is not None:
                run.thread.join(30)
        if any(run.thread is not None and run.thread.is_alive() for run in leaving):
            raise Busy("Возврат в систему ещё завершается: повторите через несколько секунд")
        self.agents.drop(session, phase="Возврат в систему отменён",
                         note="Возврат в систему отменён: подключение к DNO Recovery")

    def _settle_waiting(self, iid: str) -> None:
        """Перед новым входом: сеанс Recovery без связи, хост которого уже в системе, не держит хост."""
        session = self.agents.get(iid)
        if session is not None and session.state == "waiting" and session.link is not None:
            self._drop_if_system(session)

    def _drop_if_system(self, session: AgentSession, abort: threading.Event | None = None) -> bool:
        """Recovery без связи, а хост отвечает из обычной системы (перезагружен вручную): сеанс заканчивается."""
        try:
            device = self._device(session.iid)
        except (NotFound, Invalid):
            return False
        if not self._booted_system(session, device, abort or threading.Event()):
            return False
        self.agents.drop(session, phase="Хост в системе", note="Хост загрузился в систему, а не в DNO Recovery")
        return True

    def _save_recovery(self, session: AgentSession, *, force: bool = False) -> None:
        link = session.link
        # Ручной сеанс не переживает ядро: Recovery подключится снова сам.
        if not self._recovery_data or link.closed or session.manual or (not session.boot_id and not link.direct):
            return
        if not force and link.last_response - link.saved_at < 300:
            return
        try:
            self._recovery_data.set_secret(session.iid, "resume", link.resume_secret(session.boot_id))
            link.saved_at = link.last_response
        except Exception:
            log.warning("Не удалось сохранить сеанс Recovery для %s", session.iid)

    def _forget_recovery(self, iid: str) -> None:
        with self._lock:
            self._manual_hosts.pop(iid, None)
        if self._recovery_data:
            try:
                self._recovery_data.delete(iid, "resume")
            except Exception:
                log.warning("Не удалось удалить сеанс Recovery для %s", iid)

    def _shared_listener(self) -> Any:
        listener = self.recovery_listener
        return listener if listener is not None and listener.running else None

    def _recovery_port(self) -> int:
        """Порт ядра в профиле Recovery: на нём слушает ядро (Recovery набирает его сам) и Recovery (прямое
        подключение ядра по BootNext и «Подключиться по IP»)."""
        listener = self.recovery_listener
        if listener is not None:
            return listener.config().port
        from core.hosts.partitions.recovery_server import load_config

        return load_config(self._settings()).port

    def _recovery_password(self) -> str:
        """Хэш пароля консоли для recovery.conf: консоль спрашивает его только при ручной загрузке."""
        from core.hosts.partitions.recovery_server import console_password

        return console_password(self._settings())

    def claim_recovery(self, status: dict[str, Any], peer: str, sock: Any, reader: Any) -> bool:
        """Соединение с общего слушателя достаётся сеансу оператора, который ждёт этот хост на общем порту
        («Обратное подключение» или его повтор после обрыва): оператор ведёт хост сам."""
        listener = self._shared_listener()
        boot = str(status.get("boot_id") or "")
        for item in self.agents.items():
            session = self.agents.get(item["iid"])
            link = session.link if session is not None else None
            if (session is None or session.manual or link is None or link.shared is not listener or link.closed
                    or link.peer_address() != peer or session.state not in ("rebooting", "ready", "waiting")
                    or (session.boot_id and session.boot_id != boot)):
                continue
            link.offer(sock, reader, peer)
            log.info("Recovery %s на связи с оператором (%s)", session.iid, peer)
            return True
        return False

    def accept_manual(self, status: dict[str, Any], peer: str, sock: Any, reader: Any) -> None:
        """Recovery загружен вручную и подключился сам: сеанс без связи со списком хостов. Консоль хоста
        берёт образы и ISO хранилища и запускает восстановление или установку; ядро только исполняет её
        запросы. Сеанс живёт, пока жива эта загрузка Recovery (boot_id)."""
        from core.hosts.partitions.recovery_server import Refused

        listener = self._shared_listener()
        if listener is None:
            raise Refused("Приём подключений Recovery в ядре выключен")
        boot = re.sub(r"[^0-9a-f]", "", str(status.get("boot_id") or "").lower())[:32]
        if not boot:
            raise Refused("Recovery не сообщил идентификатор загрузки")
        iid = MANUAL_PREFIX + boot
        session = self.agents.get(iid)
        if session is not None and session.link is not None and session.link.shared is listener \
                and not session.link.closed:
            session.link.offer(sock, reader, peer)
            return
        # Прежние загрузки Recovery этого адреса больше не вернутся.
        for item in self.agents.items():
            old = self.agents.get(item["iid"])
            if old is not None and old.manual and (old.iid == iid or old.address == peer):
                self.agents.drop(old, phase="Recovery загружен заново")
        with self._lock:
            self._manual_hosts[iid] = {"iid": iid, "name": f"Recovery {peer}", "host": peer}
        session = AgentSession(iid, uuid.uuid4().hex, "recovery", state="rebooting", manual=True,
                               phase="Recovery загружен вручную и подключился к ядру")
        # peer соединения - адрес этой машины для хоста: по нему Recovery берёт установщик с ядра.
        link = RecoveryLink(sock.getsockname()[0], session.op, host=peer, shared=listener)
        session.link = link
        session.boot_id = str(status.get("boot_id") or "")
        link.offer(sock, reader, peer)
        self.agents.put(session)
        log.info("Recovery с %s подключился сам (ручной запуск)", peer)
        self._recovery_ready(session)

    def manual_host(self, iid: str) -> dict[str, Any] | None:
        """Хост ручного сеанса Recovery (его нет в списке хостов)."""
        with self._lock:
            data = self._manual_hosts.get(iid)
        return dict(data) if data else None

    def _recovery_ready(self, session: AgentSession) -> None:
        self._save_recovery(session)
        self.agents.update(session, state="ready", address=session.link.peer, since=time.time(), phase="Recovery на связи")
        CtxThread(target=self._recovery_watch, args=(session,), name="recovery-watch", daemon=True).start()

    @staticmethod
    def _recovery_address(peer: str) -> str:
        try:
            address = ipaddress.IPv4Address(peer)
        except ValueError:
            raise Invalid("Нужен локальный IPv4 ядра") from None
        if address.is_unspecified or address.is_loopback or address.is_multicast:
            raise Invalid("Нужен локальный IPv4 ядра")
        return str(address)

    def _recovery_enter(self, run: _Run, connection: CloneConnection | None, result: dict[str, Any],
                        inspect: bool = True) -> None:
        direct = run.action != "recovery_pair"
        peer = self._recovery_address(self._core_address(connection)) if connection else local_address(run.device.host)
        session = AgentSession(run.iid, uuid.uuid4().hex, "recovery")
        shared = None if direct else self._shared_listener()
        link = RecoveryLink(peer, session.op, host=run.device.host, direct=direct, shared=shared,
                            port=self._recovery_port() if direct else 0)
        link.locate = self._locator(run.iid)
        run.recovery = link
        session.link = link
        previous = self.agents.get(run.iid)
        if previous:
            if connection or not previous.link or previous.state != "waiting":
                link.shutdown()
                raise RemoteError("На хосте уже есть активный сеанс")
            previous.link.shutdown()
            self._forget_recovery(run.iid)
        self.agents.put(session)
        try:
            if connection:
                params = dict(action="boot", peer=peer, port=link.request["port"],
                              public_key_cert=recovery_keys.public_certificate(), password=self._recovery_password())
                # Перезапуск программы в промежутке между BootNext и первым ответом не теряет хост.
                self._save_recovery(session, force=True)
                reply = connection.run_script(["recovery", _encode(params)], timeout=120)
                session.boot_before = link.boot_before = str(reply.get("boot_id") or "")
                link.machine_before = str(reply.get("machine_id") or "")
                self._save_recovery(session, force=True)
                connection.close()
            phase = (f"Подключение к Recovery на {run.device.host}:{link.request['port']}" if direct else
                     f"Ожидание Recovery на {peer}:{link.request['port']}")
            if connection:
                phase = (f"Команда перезагрузки отправлена. Ожидание Recovery на "
                         f"{run.device.host}:{link.request['port']} до 10 минут")
            self._state(run, "rebooting", phase)
            self.agents.update(session, state="rebooting", phase=phase)
            status = self._await_recovery(session, run.device, 4 if run.action == "recovery_connect" else 600, run.abort)
            if not status.get("boot_id") or (status.get("agent") or {}).get("method") != "recovery":
                raise RemoteError("Хост не подтвердил запуск DNO Recovery")
            session.boot_id = status["boot_id"]
            self._recovery_ready(session)
        except Exception as error:
            if not link.closed:
                self.agents.drop(session, state="failed", error=str(error))
            raise
        if inspect:
            self._inspect(run, link)

    def _recovery_watch(self, session: AgentSession) -> None:
        """Простаивающий редактор сохраняет соединение. Во время операции канал принадлежит запуску."""
        link = session.link
        # При обрыве агент повторяет вход каждые несколько секунд. Не оставляем его ждать
        # следующей минутной проверки после того, как он уже открыл новое соединение.
        fast = False
        checked = time.monotonic()
        while not link.closed:
            # Консоль хоста ждёт ответа ядра (хранилище образов): опрос чаще.
            link.wake_watch.wait(2 if session.state == "waiting" or fast else 10)
            link.wake_watch.clear()
            if link.closed:
                return
            with self._lock:
                if session.state not in ("ready", "waiting") or link.lock.locked() or any(
                        run.iid == session.iid for run in self._runs.values()):
                    continue
            try:
                status = link.run_script(["agent-status"], timeout=4)
            except RecoveryOffline:
                if not link.closed and time.time() - link.last_response >= 1800:
                    self.agents.drop(session, state="failed", error="Истёк срок ожидания Recovery")
                    return
                if not link.closed and session.state == "ready":
                    self.agents.update(session, state="waiting", phase="Ожидание связи с Recovery")
                if not link.closed and time.monotonic() - checked >= RECOVERY_SYSTEM_CHECK:
                    checked = time.monotonic()
                    if self._drop_if_system(session):
                        return
                continue
            except RemoteError:
                continue
            if link.closed:
                return
            if status.get("boot_id") != session.boot_id:
                self.agents.drop(session, state="failed", error="Хост перезагружен")
                return
            self._save_recovery(session)
            fast = bool(status.get("console"))
            restoring = self.console.busy(session.iid) or self._clone_busy(session.iid)
            if session.state != "ready" or session.address != link.peer or (
                    session.phase != "Recovery на связи" and not restoring):
                self.agents.update(session, state="ready", address=link.peer,
                                   phase=session.phase if restoring else "Recovery на связи")
            self.console.handle(session, status)

    def _recovery_iso(self, run: _Run, connection: RecoveryLink, result: dict[str, Any]) -> None:
        from .live_source import LiveSource

        session = self.agents.ready(run.iid)
        if not session or session.link is not connection:
            raise RemoteError("Сеанс Recovery завершён")
        screen = run.body.get("screen", True) is not False
        status = connection.run_script(["agent-status"], timeout=10)
        if not status.get("screen_tls"):
            raise RemoteError("Для экрана без пароля обновите образ DNO Recovery и загрузите его заново")
        if screen and not status.get("screen_shared_x"):
            # Прежний образ запускает Xvnc в отдельном сетевом пространстве: скрипты post-install
            # Anaconda (chroot) не находят X, их окна и veyon-cli падают.
            self._note(run, result, "Образ Recovery старый: окна сценариев после установки (post-install) "
                                    "не откроются, обновите Recovery")
        self._state(run, "preparing", "Проверка LiveOS и расчёт SHA-256")
        # Установка с ISO (install через Recovery) уже прочитала образ при запуске.
        info = run.iso if run.iso is not None else install_iso.read_iso(run.body["path"], run.owner)
        with session_user.as_user(run.owner):
            handle = open(info.path, "rb")

        def progress(text: str) -> None:
            self._state(run, "rebooting" if connection.closed else "preparing", text)

        shown = {"phase": "", "at": 0.0}

        def meter(phase: str, done: int, total: int) -> None:
            # Ход - полоса окна, а не строки журнала: не чаще двух раз в секунду, начало и конец всегда.
            now = time.monotonic()
            if phase == shown["phase"] and done < total and now - shown["at"] < 0.5:
                return
            shown.update(phase=phase, at=now)
            self._state(run, "rebooting" if connection.closed else "preparing", phase,
                        done * 100 // total, done, total)

        with handle, LiveSource(connection.core_address(), handle, info, progress, meter) as source:
            thread = CtxThread(target=source.serve_forever, name="recovery-iso", daemon=True)
            thread.start()
            try:
                self._state(run, "preparing", "Передача ядра и initrd установщика")
                source.params["screen_tls"] = True
                source.params["screen"] = screen
                # Язык установщика: Recovery прежних версий поле не знает и запускает русский.
                source.params["lang"] = run.body.get("lang") or "ru_RU"
                reply = connection.run_script(["live", _encode(source.params)], timeout=600)
                self.agents.drop(session, phase="Переход в установщик")
                if not reply.get("stages"):
                    progress("Загружена старая версия Recovery без отчётов dracut. Обновите EFI перед следующим запуском")
                source.progress("Ядро и initrd проверены. Ожидание сети dracut и запроса LiveOS")
                self._wait_live(run, source, connection.peer, bool(reply.get("stages")), screen)
            finally:
                source.shutdown()
                thread.join()
        if not screen:
            self._state(run, "rebooting", "Установщик загружается с образа: продолжайте на экране хоста")
            self._install_event(run, "direct")
            return
        vnc = dict(address=connection.peer, port=SCREEN_PORT, source=SCREEN_SOURCE)
        self._state(run, "rebooting", "VNC установщика отвечает. Открытие экрана")
        result["vnc"] = vnc
        self._install_event(run, "vnc", **vnc)

    def _wait_live(self, run: _Run, source: Any, address: str, stages: bool, screen: bool = True) -> None:
        """Отправка последнего блока ещё не означает, что dracut смог подключить LiveOS.
        Без экрана dno-tool проверить нечем: после передачи образа ждём короткое время и считаем запуск сделанным."""
        start = time.monotonic()
        deadline = start + self.install_window
        notice = start + 30
        probe = None
        reason = ""
        while not run.abort.is_set():
            now = time.monotonic()
            if source.failure:
                raise RemoteError(source.failure)
            if source.sent.is_set() and probe is None and not screen:
                if run.abort.wait(DIRECT_SETTLE):
                    raise Aborted()
                if source.failure:
                    raise RemoteError(source.failure)
                return
            if source.sent.is_set() and probe is None:
                deadline = now + self.install_window
                probe = now
                self._state(run, "rebooting", "LiveOS отправлен. " + (
                    "Ожидание проверки на хосте и ответа VNC" if stages else
                    "Хост не передаёт этапы. Если видите «touch: command not found», обновите образ Recovery"))
            waiting = "запроса или передачи LiveOS" if probe is None else f"VNC {address}:{SCREEN_PORT}"
            if reason:
                waiting += ". " + reason
            if now >= deadline:
                raise RemoteError(f"Истекло время ожидания {waiting}. Последний этап: {source.last}")
            if probe is not None and now >= probe:
                reason = screen_status(address)
                if not reason:
                    if source.failure:
                        raise RemoteError(source.failure)
                    return
                probe = time.monotonic() + self.install_poll
            if now >= notice and ISO_PERCENT not in run.state:
                self._state(run, "rebooting", f"Прошло {int(now - start)} с. Ожидание {waiting}. Последний этап: {source.last}")
                notice = now + 30
            run.abort.wait(0.5)
        raise Aborted()

    def _recovery(self, run: _Run, connection: CloneConnection, result: dict[str, Any]) -> None:
        action = run.action.removeprefix("recovery_")
        params: dict[str, Any] = dict(action=action, op=uuid.uuid4().hex)
        if action == "iso":
            self._recovery_iso(run, connection, result)
            return
        if action in ("install", "status"):
            params.update(peer=self._recovery_address(self._core_address(connection)), port=self._recovery_port(),
                          public_key_cert=recovery_keys.public_certificate(), password=self._recovery_password())
        if action == "install" and run.body.get("boot_only"):
            self._state(run, "preparing", "Проверка образа и добавление DNO Recovery в меню UEFI")
            params.update(action="boot_entry", esp_partuuid=run.body["esp_partuuid"], sha256=recovery_image.SHA256)
            reply = connection.run_script(["recovery", _encode(params)], timeout=180)
        elif action == "install":
            self._state(run, "preparing", "Проверка и передача образа Recovery")
            path = run.body.get("path")
            if path is None:
                try:
                    handle = recovery_image.IMAGE.open("rb")
                except OSError as error:
                    raise RemoteError(f"Не удалось открыть образ DNO Recovery {recovery_image.IMAGE}") from error
            else:
                with session_user.as_user(run.owner):
                    handle = open(path, "rb")
            with handle:
                size = handle.seek(0, 2)
                if not 0 < size <= 1024 ** 3:
                    raise RemoteError("Размер UKI должен быть от 1 байта до 1 ГиБ")
                handle.seek(0)
                digest = hashlib.file_digest(handle, "sha256").hexdigest()
                if path is None and digest != recovery_image.SHA256:
                    raise RemoteError("Не совпала SHA-256 штатного образа DNO Recovery")
                handle.seek(0)
                params.update(size=size, sha256=digest)
                if run.body.get("esp_partuuid"):
                    params["esp_partuuid"] = run.body["esp_partuuid"]
                connection.install()
                channel = connection.channel(["recovery", _encode(params)], name="recovery")
                try:
                    reply = self._pump_iso(run, channel, handle, hashlib.sha256(), size)
                finally:
                    channel.close()
                if reply.get("sha256") != digest:
                    raise RemoteError("Не совпала контрольная сумма Recovery")
        else:
            if action == "status":
                try:
                    params["size"] = recovery_image.IMAGE.stat().st_size
                except OSError:
                    params["size"] = 0
                params["sha256"] = recovery_image.SHA256
            reply = connection.run_script(["recovery", _encode(params)], timeout=180)
            if action == "status":
                result["target"] = RecoveryTarget.model_validate(reply["target"]).model_dump()
        result["notes"] = reply["notes"]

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
        try:
            connection.run_script(["agent-leave"], timeout=60)
        except RemoteError:
            self.agents.update(session, state="ready", phase="Не удалось подтвердить перезагрузку")
            raise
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
        if isinstance(connection, RecoveryLink) and run.action in ("inspect", "recovery_pair", "recovery_connect", "agent_enter"):
            session = self.agents.ready(run.iid)
            if not session or session.link is not connection:
                raise RemoteError("Сеанс Recovery завершён")
            data = connection.inspect(session.boot_id).copy()
        else:
            data = connection.run_script(["inspect"], timeout=600)
        data.pop("stale_keys", None)
        self.remember(run.iid, data)
        if self.agents.get(run.iid) is None or isinstance(connection, RecoveryLink):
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
        if isinstance(connection, RecoveryLink):
            reply = connection.run_script(args, timeout=LEASE_TTL,
                                          on_step=lambda *step: self._step(run, *step))
            result.update(done=reply.get("done", []), notes=reply.get("notes", []))
            return reply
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
        via = body.get("via", "disk")
        if via not in ("disk", "recovery"):
            raise Invalid("Неизвестный способ установки")
        if not isinstance(body.get("screen", True), bool):
            raise Invalid("screen - да или нет")
        if via == "recovery":
            # Через DNO Recovery на диск хоста ничего не пишется, образ всегда в памяти: место и «в память» не нужны.
            try:
                info = install_iso.read_iso(body.get("iso"), owner)
            except install_iso.IsoError as error:
                raise Invalid(str(error)) from None
            if info.error:
                raise Invalid(info.error)
            if not info.live_size:
                raise Invalid("Через DNO Recovery запускается только живой образ (LiveOS)")
            self._settle_waiting(iid)
            return info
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
        try:
            args = install_iso.installer_args(installer.args, body.get("lang", "ru_RU"),
                                              support.get("network") or {}, ram=ram)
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
                    for note in reply.get("notes") or []:
                        self._note(run, result, note)
                try:
                    self._steps(run, connection, ["part-apply", _encode({"op": op, "steps": target["steps"]})], created)
                finally:
                    if target.get("unmount"):
                        try:
                            connection.run_script(["part-mount", _encode({"device": target["unmount"]})], timeout=300)
                            self._note(run, result, "Раздел %s подключён обратно" % target["unmount"])
                        except RemoteError as error:
                            self._note(run, result, "Раздел %s не подключён обратно: %s" % (target["unmount"], error))
                if created["error"]:
                    raise RemoteError("Раздел для образа не создан: " + created["error"])
                after = self._inspect(run, connection, "Анализ разметки")
                device = next((p["path"] for d in after.get("disks") or [] if d["path"] == target["disk"]
                               for p in d.get("partitions") or [] if int(p.get("start") or 0) == target["start"]), "")
                if not device:
                    raise RemoteError("Новый раздел для образа не найден на хосте")
                if target["kind"] == "shrink":
                    self._note(run, result, "Раздел %s уменьшен" % target["device"])
                self._note(run, result, "Создан раздел %s для образа" % device)
            if target["kind"] == "written":
                self._note(run, result, "Образ %s уже в разделе %s: запись пропущена" % (info.label or info.name, device))
            else:
                self._write_iso(run, connection, op, device, info)
                self._note(run, result, "Образ %s записан в %s" % (info.name, device))
            self._state(run, "applying", "Пункт загрузки установщика")
            reply = connection.run_script(["install-boot", _encode({
                "op": op, "device": device, "uuid": info.uuid, "kernel": installer.kernel,
                "initrd": installer.initrd, "args": args, "ram": ram,
                "screen": install_screen_files(run.iid) if body.get("screen", True) else None})], timeout=900)
            self._note(run, result, "Пункт загрузки установщика: %s" % (reply.get("entry") or "готов"))
        finally:
            connection.run_quiet(["unlease", op], timeout=60)
        if not body.get("screen", True):
            self._install_direct(run, connection, result, body.get("reboot", True) is not False)
            return
        network = support.get("network") or {}
        vnc = {"address": str(network.get("address") or ""), "port": SCREEN_PORT, "source": SCREEN_SOURCE}
        result["vnc"] = vnc
        with self._lock:
            self._installers[run.iid] = dict(vnc)
        if body.get("reboot", True) is False:
            self._install_event(run, "ready", **vnc)
            self._note(run, result, "Установщик загрузится при следующей перезагрузке хоста")
            return
        self._state(run, "rebooting", "Перезагрузка в установщик")
        # Установка пункта могла завершиться одновременно с закрытием сеанса SSH.
        # Повторный вход только до отправки reboot, повторять принятую команду нельзя.
        if run.abort.wait(self.reboot_check):
            raise Aborted()
        if not connection.alive():
            connection.close()
            try:
                connection = self._connection(run)
                self._note(run, result, "Команда перезагрузки будет отправлена новым соединением")
            except RemoteError:
                self._note(run, result, "Хост не на связи, ждём установщик")
                connection = None
        if connection is not None:
            connection.run_script(["reboot"], timeout=60)
            connection.close()
        self._install_event(run, "rebooting", **vnc)
        # С диском хоста запуск больше не работает: ожидание экрана хост не занимает (новый запуск, уборка
        # пункта или редактор разделов после возврата хоста в систему не получают «уже работает другой запуск»).
        with self._lock:
            if self._busy.get(run.iid) == run.run_id:
                self._busy.pop(run.iid, None)
        if not self._wait_vnc(run, vnc["address"]):
            raise RemoteError("Экран установщика не ответил за %d мин: посмотрите экран хоста" % (self.install_window // 60))
        self._install_event(run, "vnc", **vnc)

    def _install_direct(self, run: _Run, connection: Any, result: dict[str, Any], reboot: bool) -> None:
        """Установщик загружается с образа как есть, без экрана dno-tool: дальше человек работает за хостом.
        Ядро ждать нечего, хост запуск больше не занимает."""
        if not reboot:
            self._install_event(run, "ready")
            self._note(run, result, "Установщик загрузится при следующей перезагрузке хоста")
            return
        self._state(run, "rebooting", "Перезагрузка в установщик")
        if run.abort.wait(self.reboot_check):
            raise Aborted()
        if connection.alive():
            connection.run_script(["reboot"], timeout=60)
        connection.close()
        self._install_event(run, "direct")
        self._note(run, result, "Установщик загружается с образа: продолжайте на экране хоста")

    def _install_recovery(self, run: _Run, connection: Any, result: dict[str, Any]) -> None:
        """Установка через DNO Recovery: на диск хоста ничего не пишется. Хост в системе перезагружается в
        Recovery (запись UEFI BootNext), из открытого сеанса - сразу; затем ядро раздаёт ядро, initrd и LiveOS
        по HTTPS, установщик загружается в память (kexec), экран - TLS на SCREEN_PORT без пароля."""
        info = run.iso
        if not isinstance(connection, RecoveryLink):
            self._state(run, "preparing", "Проверка хоста")
            try:
                support = connection.run_script(["install-support", _encode({"peer": self._core_address(connection)})],
                                                timeout=120)
            except RemoteError as error:
                log.warning("Проверка памяти хоста %s перед DNO Recovery не удалась: %s", run.iid, error)
                support = {}
            need = info.live_size + INSTALL_RAM_SPARE
            memory = int(support.get("memory") or 0)
            if memory and memory < need:
                raise RemoteError("Памяти хоста мало для установщика в памяти: нужно %d МиБ" % (need // (1024 * 1024)))
            self._recovery_enter(run, connection, result, inspect=False)
            self._note(run, result, "Хост загружен в DNO Recovery")
            connection = run.recovery
        else:
            self._note(run, result, "Хост уже в DNO Recovery: перезагрузка не нужна")
        self._recovery_iso(run, connection, result)
        self._note(run, result, "Установщик %s запущен в памяти хоста" % (info.label or info.name))
        if "vnc" in result:
            with self._lock:
                self._installers[run.iid] = dict(result["vnc"])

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
        """Ждать, пока экран установщика (TLS на SCREEN_PORT) ответит приветствием RFB."""
        deadline = time.monotonic() + self.install_window
        if run.abort.wait(self.install_poll):
            raise Aborted()
        while time.monotonic() < deadline:
            if self._screen_ready(address, run.iid):
                return True
            self._state(run, "rebooting", "Ожидание установщика")
            if run.abort.wait(self.install_poll):
                raise Aborted()
        return False
