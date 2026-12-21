"""Запуски инструмента «Клонирование разделов» для окон.

Действия:
- inspect - анализ разметки хостов (источник или цели), результат хранится в ядре INSPECT_TTL секунд
  с последнего обращения;
- dry_run - проверка без изменений: свежий анализ целей, сверка с планом, команды разметки в журнал;
- clone - перенос: цели волнами по options.parallel (1, 2, 4, 8, 16), в волне разметка целей,
  затем поток каждого раздела источника сразу на все цели волны, затем fstab целей;
- save_image - образ: потоки выбранных разделов источника в один файл на компьютере ядра
  (images.py: архив tar, описание образа последним членом).

Источник - хост или открытый образ (iid "image:<...>", open_image): тогда потоки разделов читаются
из файла образа и идут целям через ядро. Формат потока раздела (format): tar, образ раздела или
кадры btrfs (подтома через btrfs send), если источник btrfs с подтомами и у всех целей волны есть
btrfs-progs (а копирование файлов - в btrfs).

Путь данных (options.transport): relay - поток источника идёт через ядро и раздаётся целям
(pump.py), direct - источник сам передаёт целям по SSH с временным ключом root, который ядро
кладёт в authorized_keys цели на время операции (принудительная команда, срок, адреса источника)
и убирает в конце; цель, к которой источник не подключился, получает поток через ядро.

События (у всех client_id и run_id):
- clone.hosts {items: [{iid, role, state, phase, percent, bytes_done, bytes_total, rate, error,
  warnings, inspect?, partitions?, transport?}]} - порции не чаще раза в 50 мс;
- clone.log {entries: [{iid, host, message}]};
- clone.finished {action, aborted, ok, failed} - после последней порции.
"""

from __future__ import annotations

import base64
import copy
import json
import logging
import re
import threading
import time
import uuid
from dataclasses import dataclass, field
from typing import Any, Callable

from protocol.recovery import IMAGE_MODE
from core.hosts.clone.recovery import RecoveryConnection
from core.commands.device import Device
from core.context import CtxThread, CtxTimer
from core.errors import Busy, CoreError, Invalid, NotFound
from core.hosts.clone import images, keys, plan as planner
from core.hosts.clone.pump import relay
from core.hosts.clone.remote import Aborted, CloneConnection, ConnectSettings, RemoteError
from core.services.pools import TrackedThreadPoolExecutor

log = logging.getLogger(__name__)

ACTIONS = ("inspect", "dry_run", "clone", "save_image")
ACTIVE = planner.ACTIVE
TRANSPORTS = ("relay", "direct")
# Целей в волне: от 1 до PARALLEL_MAX.
PARALLEL_MAX = 32
# Через сколько секунд после итога экран цели возвращается к прежней консоли.
SCREEN_DELAY = 20
COMPRESSION = ("auto", "off")
FLUSH_INTERVAL = 0.05
INSPECT_TTL = 1800.0
LEASE_TTL = 7200
KEY_HOURS = 3
CLIENT_GRACE = 60.0
# Ожидание цели после перезагрузки (сжатие ext в initramfs идёт до загрузки системы).
REBOOT_WINDOW = 1200.0
REBOOT_POLL = 5.0
GUARD_NOTE = "страховка на цели вернёт fstab и initramfs через 30 минут после загрузки"
# Перенос заданием DNO Recovery: сколько ждать запроса Recovery цели после передачи задания (перезагрузка,
# установка Recovery, его ожидание связи) и как часто смотреть на задание.
RECOVERY_WINDOW = 3600.0
RECOVERY_POLL = 2.0
# Итоговые состояния задания Recovery, при которых цель переноса уже не попросит.
JOB_OVER = ("done", "failed", "expired", "interrupted", "cancelled")
RUN_ID_RE = re.compile(r"^[0-9A-Za-z-]{1,64}$")
class Stale(CoreError):
    """Анализ или план устарел: окно должно повторить анализ или пересчитать план.

    `hosts` - хосты, чей анализ устарел или не выполнялся: окно анализирует заново только их.
    """

    code = "stale"
    status = 409

    def __init__(self, message: str, hosts: list[str] | None = None) -> None:
        super().__init__(message)
        self.hosts = list(hosts or [])

    def details(self) -> dict:
        return {"hosts": self.hosts} if self.hosts else {}


LABELS = {"inspect": "Анализ разметки", "dry_run": "Проверка клонирования", "clone": "Клонирование разделов",
          "save_image": "Сохранение образа"}


def _measure_rate(host: Any, now: float | None = None) -> None:
    """Скорость передачи хоста (байт/с): замер не чаще раза в секунду, сглаживание 0,6 / 0,4.

    По ней окно считает скорость и оставшееся время; без неё у строки нет ни того, ни другого.
    """
    now = time.monotonic() if now is None else now
    if not host.rate_at:
        host.rate_at, host.rate_bytes = now, host.bytes_done
        return
    span = now - host.rate_at
    if span >= 1.0:
        speed = max(0.0, (host.bytes_done - host.rate_bytes) / span)
        host.rate = speed if not host.rate else host.rate * 0.6 + speed * 0.4
        host.rate_at, host.rate_bytes = now, host.bytes_done

def _encode(data: dict[str, Any]) -> str:
    return base64.b64encode(json.dumps(data, ensure_ascii=False).encode("utf-8")).decode("ascii")


def _is_node_ref(iid: str) -> bool:
    from protocol.hosts import split_host_ref

    return split_host_ref(iid)[0] is not None


class _JobWait:
    """Цель ждёт своего DNO Recovery: задание передано, Recovery задания просит перенос (job_restore).

    closed - ожидание кончилось (отмена, срок, итог): запрос, пришедший позже, получает отказ."""

    def __init__(self) -> None:
        self.lock = threading.Lock()
        self.event = threading.Event()
        self.closed = False
        self.job_id = ""
        self.session: Any = None
        self.request_id = ""
        self.inspect: dict[str, Any] = {}
        self.mapping: dict[str, str] = {}
        self.reply: Callable[[Any, dict[str, Any]], None] | None = None
        self.replied = False


@dataclass(eq=False)
class _Host:
    iid: str
    device: Device
    role: str
    rows: list[dict[str, Any]] = field(default_factory=list)
    inspect: dict[str, Any] = field(default_factory=dict)
    recovery: Any = None
    connection: CloneConnection | None = None
    prepared: dict[str, dict[str, Any]] = field(default_factory=dict)
    done_keys: list[str] = field(default_factory=list)
    errors: list[str] = field(default_factory=list)
    warnings: list[str] = field(default_factory=list)
    failed: bool = False
    relay_only: bool = False
    authorized: bool = False
    bytes_total: int = 0
    bytes_done: int = 0
    rate: float = 0.0
    rate_at: float = 0.0
    rate_bytes: int = 0
    parts: dict[str, dict[str, Any]] = field(default_factory=dict)
    # Подготовка перезагрузки сделана (initramfs, fstab, таймер), а уборки ещё не было.
    offline_pending: bool = False
    # Вложенные точки, которые разметка отключила (например /boot/efi внутри /boot): подключить в конце.
    remount: list[str] = field(default_factory=list)
    leased: bool = False
    # Ход показывается на экране цели (screen-on выполнен), последняя ошибка - для итога на экране.
    screen: bool = False
    error: str = ""
    # Заменяемые разделы, которые цель вернула из резервной копии после сбоя (их fstab не трогается).
    restored: list[str] = field(default_factory=list)
    # Перенос заданием DNO Recovery: разметка цели в системе (по ней сверяется анализ до задания; inspect - она же
    # глазами Recovery) и ожидание запроса Recovery задания.
    system_inspect: dict[str, Any] = field(default_factory=dict)
    job: _JobWait | None = None
    # Диск целиком: сведения plan_disk этой цели (новая таблица, разделы источника на прежних местах).
    disk: dict[str, Any] | None = None


@dataclass
class _Run:
    client_id: str
    run_id: str
    action: str
    hosts: list[_Host]
    options: dict[str, Any]
    source: _Host | None = None
    sources: list[dict[str, Any]] = field(default_factory=list)
    op: str = ""
    cancel: threading.Event = field(default_factory=threading.Event)
    hard: threading.Event = field(default_factory=threading.Event)
    detach: threading.Event = field(default_factory=threading.Event)
    lock: threading.Lock = field(default_factory=threading.Lock)
    pending: dict[str, dict[str, Any]] = field(default_factory=dict)
    states: dict[str, dict[str, Any]] = field(default_factory=dict)
    logs: list[dict[str, str]] = field(default_factory=list)
    connections: set = field(default_factory=set)
    ok: int = 0
    failed: int = 0
    thread: threading.Thread | None = None
    pool: TrackedThreadPoolExecutor | None = None
    finished: bool = False
    # Образ: источник (развёртывание) - {path, data, owner, members}, приёмник (save_image) - {path, owner}.
    image: dict[str, Any] | None = None
    # Наблюдатель запуска без окна (консоль DNO Recovery): получает те же события, что и окно.
    listener: Callable[[str, dict[str, Any]], None] | None = None
    # Диск целиком на цели: выбор окна (_disk_choice: диск источника, выравнивание, размеры); раскладка
    # каждой цели - _Host.disk.
    disk_choice: dict[str, Any] | None = None
    # Сохранение диска целиком: путь диска источника (описание образа хранит все его разделы).
    whole_disks: frozenset[str] = frozenset()
    # Цели переносятся заданием DNO Recovery (план строился по разметке без подключённых разделов).
    recovery: bool = False
    # Пользователь программы: автор заданий Recovery.
    owner: Any = None


class CloneService:
    def __init__(self, publish: Callable[[str, dict], Any], hosts: Callable[[str], dict],
                 settings: Callable[[], dict[str, Any]], threads: Callable[[], int],
                 has_stream: Callable[[str], bool] | None = None) -> None:
        self._publish = publish
        self._hosts = hosts
        self._settings = settings
        self._threads = threads
        self._has_stream = has_stream or (lambda _client: False)
        self._lock = threading.Lock()
        self._runs: dict[str, _Run] = {}
        self._busy: dict[str, str] = {}
        self._inspections: dict[str, tuple[float, dict[str, Any]]] = {}
        self._timers: dict[str, threading.Timer] = {}
        # Открытые образы: iid источника -> {path, data, owner, members}.
        self._images: dict[str, dict[str, Any]] = {}
        # Хост в режиме обслуживания редактора разделов (вход туда - только временным ключом редактора).
        self.partition_lock = threading.Lock()
        self.recovery_session: Callable[[str], Any] = lambda _iid: None
        # Причина, по которой сеанс Recovery хоста недоступен (текст отказа).
        self.recovery_refusal: Callable[[str], str] = lambda _iid: ""
        self.agent_busy: Callable[[str], bool] = lambda _iid: False
        # Задания DNO Recovery для целей (редактор разделов: dispatch_clone_job, recovery_check, job_state,
        # agent_phase, forget_job); None - перенос заданием недоступен.
        self.recovery_jobs: Any = None
        self.recovery_window = RECOVERY_WINDOW
        self.recovery_poll = RECOVERY_POLL

    # ------------------------------------------------------------------ анализ в памяти

    def remember(self, iid: str, data: dict[str, Any]) -> None:
        with self._lock:
            self._inspections[iid] = (time.monotonic(), data)

    def inspection(self, iid: str) -> dict[str, Any]:
        if isinstance(iid, str) and iid.startswith("image:"):
            with self._lock:
                opened = self._images.get(iid)
            if opened is None:
                raise Stale("Образ не открыт: откройте его заново")
            return images.image_inspect(opened["data"])
        return self._inspections_of([iid])[iid]

    def _inspections_of(self, iids: list[str]) -> dict[str, dict[str, Any]]:
        """Анализы хостов; срок отсчитывается от последнего обращения, пока окно строит план.

        Перед изменениями запуск всё равно анализирует хосты заново и сверяет с планом, поэтому
        продление срока безопасно. Устаревшие перечисляются все сразу.
        """
        now = time.monotonic()
        out: dict[str, dict[str, Any]] = {}
        stale: list[str] = []
        with self._lock:
            for iid in iids:
                entry = self._inspections.get(iid)
                if entry is None or now - entry[0] > INSPECT_TTL:
                    stale.append(iid)
                    continue
                self._inspections[iid] = (now, entry[1])
                out[iid] = entry[1]
        if stale:
            raise Stale("Анализ разметки устарел или не выполнялся: повторите анализ", stale)
        return out

    def host_busy(self, iid: str) -> bool:
        """Хост занят запуском клонирования (не анализом)."""
        with self._lock:
            return iid in self._busy

    # ------------------------------------------------------------------ образы

    def open_image(self, path: Any, owner: Any = None) -> dict[str, Any]:
        """Прочитать файл образа и запомнить его как источник; ответ - сведения и анализ для окна."""
        file, data, members = images.read_manifest(path, owner)
        summary = images.image_summary(file, data)
        with self._lock:
            self._images[summary["id"]] = {"path": file, "data": data, "owner": owner, "members": members}
        return summary

    @staticmethod
    def check_image_file(path: Any, owner: Any = None) -> dict[str, Any]:
        return images.check_file(path, owner)

    def _image_source(self, iid: str) -> dict[str, Any]:
        with self._lock:
            opened = self._images.get(iid)
        if opened is None:
            raise Stale("Образ не открыт: откройте его заново")
        return opened

    def _device(self, iid: str) -> Device:
        if not isinstance(iid, str) or not iid:
            raise Invalid("Нужен iid хоста")
        if _is_node_ref(iid):
            raise Invalid("Хосты нод не поддерживаются")
        try:
            return Device.from_host(self._hosts(iid))
        except Exception:  # noqa: BLE001 - хоста нет в списке
            raise NotFound(f"Хост не найден: {iid}") from None

    # ------------------------------------------------------------------ план

    def _selection(self, body: dict[str, Any]) -> tuple[str, list[dict[str, Any]], list[str], dict[str, Any], bool]:
        source = body.get("source")
        partitions = body.get("partitions")
        targets = body.get("targets")
        pins = body.get("pins") or {}
        if not isinstance(source, str) or not source:
            raise Invalid("Не выбран источник")
        if body.get("disk") is not None and not partitions:
            partitions = []
        elif not isinstance(partitions, list) or not partitions:
            raise Invalid("Не выбраны разделы")
        if any(not isinstance(p, dict) or not isinstance(p.get("key"), str) for p in partitions):
            raise Invalid("partitions - список объектов с key")
        if not isinstance(targets, list) or any(not isinstance(t, str) or not t for t in targets):
            raise Invalid("targets - список iid")
        targets = list(dict.fromkeys(targets))
        if source in targets:
            raise Invalid("Источник не может быть целью")
        if not isinstance(pins, dict) or any(not isinstance(v, dict) for v in pins.values()):
            raise Invalid("pins - объект {iid: {ключ: выбор}}")
        allow_reboot = body.get("allow_reboot", False)
        if not isinstance(allow_reboot, bool):
            raise Invalid("allow_reboot - true или false")
        return source, partitions, targets, pins, allow_reboot

    @staticmethod
    def _disk_choice(body: dict[str, Any]) -> dict[str, Any] | None:
        """Диск целиком: {image: диск источника (хоста или образа), target: диск цели, targets: {iid: диск цели}
        (у этих целей диск другой), align, sizes, skip} или None."""
        disk = body.get("disk")
        if disk is None:
            return None
        if (not isinstance(disk, dict) or not isinstance(disk.get("image"), str) or not disk["image"]
                or not isinstance(disk.get("target"), str) or not disk["target"]):
            raise Invalid("disk - объект {image, target, align?}: диск источника, диск цели и выравнивание")
        targets = disk.get("targets") or {}
        if not isinstance(targets, dict) or not all(isinstance(k, str) and isinstance(v, str) and v
                                                    for k, v in targets.items()):
            raise Invalid("targets - объект {iid: диск цели}")
        align = disk.get("align", "keep")
        if align not in planner.ALIGN_MODES:
            raise Invalid("align - " + ", ".join(planner.ALIGN_MODES))
        sizes = disk.get("sizes") or {}
        if not isinstance(sizes, dict) or not all(isinstance(k, str) and isinstance(v, int) and not isinstance(v, bool)
                                                  and v > 0 for k, v in sizes.items()):
            raise Invalid("sizes - объект {ключ раздела образа: размер в байтах}")
        skip = disk.get("skip") or []
        if not isinstance(skip, list) or not all(isinstance(k, str) for k in skip):
            raise Invalid("skip - список ключей разделов образа")
        offline = disk.get("offline", False)
        if not isinstance(offline, bool):
            raise Invalid("offline - true или false")
        return {"image": disk["image"], "target": disk["target"], "targets": dict(targets), "align": align,
                "sizes": dict(sizes), "skip": sorted(set(skip)), "offline": offline}

    @staticmethod
    def _recovery_mode(body: dict[str, Any]) -> bool:
        """recovery_job - цели переносятся заданием DNO Recovery: план по разметке без подключённых разделов
        (recovery - другое: работа в уже открытом сеансе Recovery, IMAGE_MODE)."""
        recovery = body.get("recovery_job", False)
        if not isinstance(recovery, bool):
            raise Invalid("recovery_job - true или false")
        if recovery and body.get(IMAGE_MODE):
            raise Invalid("recovery_job и recovery вместе не используются")
        return recovery

    def plan(self, body: dict[str, Any]) -> dict[str, Any]:
        return self._compute(*self._selection(body), disk=self._disk_choice(body),
                             recovery=self._recovery_mode(body))[0]

    def _compute(self, source: str, partitions, targets, pins, allow_reboot: bool = False,
                 disk: dict[str, Any] | None = None, recovery: bool = False):
        if not (isinstance(source, str) and source.startswith("image:")):
            # Источник и цели проверяются вместе: окно узнаёт сразу все устаревшие анализы.
            self._inspections_of([source, *targets])
        source_inspect = self.inspection(source)
        try:
            if disk is not None:
                if source.startswith("image:"):
                    whole = planner.disk_selection(source_inspect, disk["image"])
                else:
                    # Диск хоста: раздел загрузчика BIOS переносится образом раздела (без него диск BIOS с GPT
                    # не загрузится); анализ в кэше не меняется.
                    source_inspect = copy.deepcopy(source_inspect)
                    whole = self._whole_selection(source_inspect, disk["image"])
                partitions = [p for p in whole if p["key"] not in disk.get("skip", ())]
            sources = planner.source_rows(source_inspect, partitions)
        except ValueError as error:
            raise Invalid(str(error)) from None
        if not sources:
            raise Invalid("Не выбраны разделы")
        inspects = {iid: self.inspection(iid) for iid in targets}
        if recovery:
            # В Recovery система цели не загружена: подключённые разделы и подкачка не мешают, перезагрузка не нужна.
            inspects = {iid: planner.offline_view(data) for iid, data in inspects.items()}
            allow_reboot = False
        layouts: dict[str, dict[str, Any]] = {}
        if disk is not None:
            plans = {}
            for iid in targets:
                plans[iid], layouts[iid] = planner.plan_disk(
                    sources, source_inspect, inspects[iid], disk["image"],
                    (disk.get("targets") or {}).get(iid) or disk["target"], disk["align"], disk.get("sizes"),
                    set(disk.get("skip", ())), bool(disk.get("offline")) or recovery)
        else:
            plans = planner.plan_all(sources, inspects, pins, allow_reboot)
        digest = planner.plan_hash(source, sources, source_inspect, plans, inspects, recovery)
        items = []
        for iid in targets:
            rows = plans[iid]
            active = [r for r in rows if r["action"] in ACTIVE]
            reason = "" if active else "Ни один раздел не помещается на цель" if any(
                r["action"] == "none" for r in rows) else "Ничего не переносится"
            item = {"iid": iid, "rows": rows, "ok_rows": len(active), "reason": reason}
            if recovery:
                item["recovery_job"] = True
            if iid in layouts:
                item["disk"] = layouts[iid]
                item["reason"] = layouts[iid]["reason"] or reason
            items.append(item)
        return {"targets": items, "plan_hash": digest}, sources, plans, inspects, source_inspect

    # ------------------------------------------------------------------ запуск

    def start(self, client_id: str, body: dict[str, Any], owner: Any = None,
              listener: Callable[[str, dict[str, Any]], None] | None = None) -> dict[str, Any]:
        run_id = str(body.get("run_id") or "")
        action = str(body.get("action") or "")
        if not RUN_ID_RE.match(run_id):
            raise Invalid("Неверный номер запуска")
        if action not in ACTIONS:
            raise Invalid(f"Неизвестное действие: {action}")
        options = self._options(action, body.get("options") or {})
        if action == "inspect":
            items = body.get("items")
            if not isinstance(items, list) or not items:
                raise Invalid("Не выбраны хосты")
            hosts = []
            for item in items:
                iid = item.get("iid") if isinstance(item, dict) else None
                if iid in (h.iid for h in hosts):
                    continue
                hosts.append(_Host(iid, self._device(iid), "inspect"))
            run = _Run(client_id, run_id, action, hosts, options)
        elif action == "save_image":
            run = self._save_run(client_id, run_id, body, options, owner)
        else:
            source_iid, partitions, targets, pins, allow_reboot = self._selection(body)
            if not targets:
                raise Invalid("Не выбраны цели")
            image = None
            if source_iid.startswith("image:"):
                image = dict(self._image_source(source_iid))
                name = image["path"].stem
                source_host = _Host(source_iid, Device(iid=source_iid, name=f"Образ {name}", host=str(image["path"])),
                                    "source")
            else:
                source_host = _Host(source_iid, self._device(source_iid), "source")
            target_hosts = [_Host(iid, self._device(iid), "target") for iid in targets]
            disk = self._disk_choice(body)
            recovery = self._recovery_mode(body)
            if recovery and self.recovery_jobs is None:
                raise Invalid("Задания DNO Recovery недоступны")
            result, sources, plans, inspects, source_inspect = self._compute(source_iid, partitions, targets, pins,
                                                                             allow_reboot, disk, recovery)
            if disk is not None and disk.get("offline"):
                raise Invalid("План для DNO Recovery (offline) только проверяется: запуск - заданием Recovery")
            layouts = {item["iid"]: item["disk"] for item in result["targets"] if item.get("disk") is not None}
            refused = [(iid, layout["reason"]) for iid, layout in layouts.items() if layout.get("reason")]
            if refused:
                raise Invalid(refused[0][1] if len(targets) == 1 else "; ".join(
                    f"{self._device(iid).name or iid}: {reason}" for iid, reason in refused))
            if action == "clone":
                if options.get("confirm") is not True:
                    raise Invalid("Клонирование нужно подтвердить")
                if options.get("plan_hash") != result["plan_hash"]:
                    raise Stale("План устарел: обновите его")
            for host in target_hosts:
                host.rows = plans[host.iid]
                host.inspect = inspects[host.iid]
                host.disk = layouts.get(host.iid)
                if recovery:
                    # Поток идёт только через ядро: в Recovery нет входа по SSH для источника и консоли хода.
                    host.system_inspect = self.inspection(host.iid)
                    host.relay_only = True
            if recovery:
                options.update(transport="relay", screen=False)
            source_host.inspect = source_inspect
            hosts = target_hosts if action == "dry_run" else [source_host] + target_hosts
            run = _Run(client_id, run_id, action, hosts, options, source=source_host, sources=sources, image=image,
                       disk_choice=disk, recovery=recovery, owner=owner)
            run.op = uuid.uuid4().hex[:16]
        run.listener = listener
        with self.partition_lock, self._lock:
            if body.get(IMAGE_MODE):
                if body[IMAGE_MODE] is not True or action not in ("save_image", "clone") or run.image is None:
                    raise Invalid("Recovery поддерживает сохранение и восстановление образов")
                devices = [h for h in run.hosts if not h.iid.startswith("image:")]
                if len(devices) != 1:
                    raise Invalid("Выберите один хост Recovery")
                device = devices[0]
                session = self.recovery_session(device.iid)
                if not session or session.method != "recovery" or not session.link:
                    raise Busy(self.recovery_refusal(device.iid) or "Нет свободного сеанса Recovery")
                if any(row.get("reboot") for row in device.rows):
                    raise Invalid("В Recovery недоступна разметка с перезагрузкой")
                device.recovery = session
                run.options.update(transport="relay", screen=False)
            if run_id in self._runs:
                raise Invalid("Запуск с таким номером уже идёт")
            if action != "inspect":
                # Образ-источник не занимается: из одного образа можно разворачивать несколько запусков.
                lockable = [h for h in run.hosts if not h.iid.startswith("image:")]
                agents = [h.device.name or h.iid for h in lockable if not h.recovery and self.agent_busy(h.iid)]
                if agents:
                    raise Busy("Хосты в режиме обслуживания (редактор разделов): " + ", ".join(agents))
                taken = [h.device.name or h.iid for h in lockable if h.iid in self._busy]
                if taken:
                    raise Busy("Хосты заняты другой операцией клонирования: " + ", ".join(taken))
                for host in lockable:
                    self._busy[host.iid] = run_id
            self._runs[run_id] = run
        for host in run.hosts:
            self._emit(run, host, state="queued", phase="В очереди", percent=None, error="", warnings=[],
                       role=host.role)
        run.thread = CtxThread(target=self._work, args=(run,), name="clone", daemon=True)
        run.thread.start()
        return {"run_id": run_id, "hosts": len(run.hosts), "op": run.op}

    def _save_run(self, client_id: str, run_id: str, body: dict[str, Any], options: dict[str, Any],
                  owner: Any) -> _Run:
        """Запуск сохранения образа: источник - хост, разделы, файл (новый или прежний образ) и имя."""
        source_iid = body.get("source")
        partitions = body.get("partitions")
        target = body.get("image")
        whole = body.get("disk")
        if not isinstance(source_iid, str) or not source_iid or source_iid.startswith("image:"):
            raise Invalid("Источник образа - хост")
        disks = [whole] if isinstance(whole, str) else whole
        if disks is not None and (not isinstance(disks, list) or not disks
                                  or not all(isinstance(d, str) and d for d in disks)):
            raise Invalid("disk - путь диска источника или список путей")
        if partitions is not None and (not isinstance(partitions, list) or any(
                not isinstance(p, dict) or not isinstance(p.get("key"), str) for p in partitions)):
            raise Invalid("Не выбраны разделы")
        # Копия: раздел загрузчика BIOS помечается сохраняемым только для этого запуска.
        source_inspect = copy.deepcopy(self.inspection(source_iid)) if disks else None
        if disks:
            # Диски целиком и отдельные разделы других дисков - в одном образе.
            selected = {p["key"]: p for p in partitions or []}
            for disk in disks:
                selected.update({p["key"]: p for p in self._whole_selection(source_inspect, disk)})
            partitions = list(selected.values())
        if not isinstance(partitions, list) or not partitions or any(
                not isinstance(p, dict) or not isinstance(p.get("key"), str) for p in partitions):
            raise Invalid("Не выбраны разделы")
        if not isinstance(target, dict):
            raise Invalid("image - объект {path}")
        if source_inspect is None:
            source_inspect = self.inspection(source_iid)
        try:
            sources = planner.source_rows(source_inspect, partitions)
        except ValueError as error:
            raise Invalid(str(error)) from None
        if not any(s["kind"] == "fs" for s in sources):
            raise Invalid("Не выбраны разделы с данными")
        source_host = _Host(source_iid, self._device(source_iid), "source")
        source_host.inspect = source_inspect
        state = images.check_file(target.get("path"), owner)
        if not state["ok"]:
            raise Invalid(state["reason"])
        path = images.image_path(target.get("path"))
        image = {"path": path, "owner": owner}
        run = _Run(client_id, run_id, "save_image", [source_host], options, source=source_host, sources=sources,
                   image=image, whole_disks=frozenset(disks or ()))
        run.op = uuid.uuid4().hex[:16]
        return run

    @staticmethod
    def _whole_selection(inspect: dict[str, Any], path: str) -> list[dict[str, Any]]:
        """Разделы диска для образа диска целиком: все, что можно прочитать, и подкачка (её описание).

        Раздел загрузчика BIOS (без ФС, мегабайт) сохраняется образом раздела: без него диск BIOS с GPT
        не загрузится. Остальные недоступные разделы попадают в описание без данных (окно восстановления
        создаёт их пустыми и предупреждает).
        """
        disk = next((d for d in inspect.get("disks") or [] if d.get("path") == path), None)
        if disk is None:
            raise Invalid(f"Нет диска {path}")
        selection = []
        for part in disk.get("partitions") or []:
            if part.get("extended"):
                continue
            if (not part.get("available") and str(part.get("parttype") or "").lower() == planner.BIOS_GRUB_GUID
                    and not part.get("holders")):
                part.update(available=True, method="image", reason="")
            if part.get("available") or part.get("swap"):
                selection.append({"key": part["key"]})
        if not any(p.get("available") for p in disk.get("partitions") or []):
            raise Invalid(f"На диске {path} нет разделов, которые можно сохранить")
        return selection

    @staticmethod
    def _options(action: str, options: Any) -> dict[str, Any]:
        if not isinstance(options, dict):
            raise Invalid("options - объект")
        if action == "inspect":
            return {}
        if action == "save_image":
            compression = options.get("compression", "auto")
            if compression not in COMPRESSION:
                raise Invalid("compression: auto или off")
            return {"compression": compression, "transport": "relay", "parallel": 1, "screen": False}
        transport = options.get("transport", "relay")
        parallel = options.get("parallel", 4)
        compression = options.get("compression", "auto")
        if transport not in TRANSPORTS:
            raise Invalid("transport: relay или direct")
        screen = options.get("screen", False)
        if type(parallel) is not int or not 1 <= parallel <= PARALLEL_MAX:
            raise Invalid(f"parallel: от 1 до {PARALLEL_MAX}")
        if compression not in COMPRESSION:
            raise Invalid("compression: auto или off")
        if type(screen) is not bool:
            raise Invalid("screen: true или false")
        return {"transport": transport, "parallel": parallel, "compression": compression, "screen": screen,
                "confirm": options.get("confirm") is True, "plan_hash": options.get("plan_hash")}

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
        self._tell(run, kind, data)

    @staticmethod
    def _tell(run: _Run, kind: str, data: dict[str, Any]) -> None:
        if run.listener is None:
            return
        try:
            run.listener(kind, data)
        except Exception:  # noqa: BLE001 - наблюдатель не останавливает запуск
            log.exception("Наблюдатель запуска клонирования")

    def _emit(self, run: _Run, host: _Host, **values: Any) -> None:
        with run.lock:
            run.pending.setdefault(host.iid, {"iid": host.iid}).update(values)
            run.states.setdefault(host.iid, {"iid": host.iid}).update(
                {k: v for k, v in values.items() if k != "inspect"})

    def _log(self, run: _Run, host: _Host, message: str) -> None:
        with run.lock:
            run.logs.append({"iid": host.iid, "host": host.device.name or host.device.host, "message": message})

    def _flush(self, run: _Run) -> None:
        with run.lock:
            items, run.pending = list(run.pending.values()), {}
            logs, run.logs = run.logs, []
            if items:
                self._event(run, "clone.hosts", {"items": items})
            if logs:
                self._event(run, "clone.log", {"entries": logs})

    def run_state(self, run_id: str, client_id: str | None = None) -> dict[str, Any]:
        with self._lock:
            run = self._runs.get(run_id)
        if run is None or (client_id and run.client_id != client_id):
            raise NotFound("Запуск не найден")
        with run.lock:
            return {"run_id": run_id, "action": run.action, "items": [dict(v) for v in run.states.values()]}

    # ------------------------------------------------------------------ работа

    def _work(self, run: _Run) -> None:
        stop = threading.Event()

        def flusher() -> None:
            while not stop.wait(FLUSH_INTERVAL):
                self._flush(run)

        flushing = CtxThread(target=flusher, name="clone-flush", daemon=True)
        flushing.start()
        try:
            if run.action == "inspect":
                self._inspect_all(run)
            elif run.action == "save_image":
                self._save_image(run)
            else:
                self._clone(run)
        except Exception as error:  # noqa: BLE001 - запуск не роняет ядро
            for host in run.hosts:
                state = run.states.get(host.iid, {}).get("state")
                if state not in ("done", "failed", "cancelled"):
                    self._emit(run, host, state="failed", phase="Ошибка",
                               error=f"Ошибка запуска: {type(error).__name__}: {error}")
        finally:
            for host in run.hosts:
                self._release(run, host)
            ok = failed = 0
            for host in run.hosts:
                state = run.states.get(host.iid, {}).get("state")
                # Итог переноса считается по целям: источник виден своей строкой.
                counted = run.action in ("inspect", "save_image") or host.role != "source"
                if state == "done":
                    ok += 1 if counted else 0
                else:
                    failed += 1 if counted else 0
                    if state not in ("failed", "cancelled"):
                        self._emit(run, host, state="cancelled" if run.cancel.is_set() else "failed",
                                   phase="Отменено" if run.cancel.is_set() else "Не выполнено")
            for host in run.hosts:
                # Recovery цели, который ждёт итога переноса, получает его и при сбое запуска.
                self._recovery_done(run, host)
            run.ok, run.failed = ok, failed
            stop.set()
            flushing.join(1)
            self._flush(run)
            aborted = run.cancel.is_set() or run.hard.is_set()
            finished = {"action": run.action, "aborted": aborted, "ok": ok, "failed": failed}
            if not run.detach.is_set():
                self._event(run, "clone.finished", finished)
            else:
                self._tell(run, "clone.finished", finished)
            with self._lock:
                self._runs.pop(run.run_id, None)
                for host in run.hosts:
                    if self._busy.get(host.iid) == run.run_id:
                        self._busy.pop(host.iid, None)

    def _connect(self, run: _Run, host: _Host, quiet: bool = False) -> CloneConnection:
        if host.connection is not None and host.connection.alive():
            return host.connection
        if not quiet:
            self._emit(run, host, state="connecting", phase="Подключение", percent=None)
        connection = (RecoveryConnection(host.recovery) if host.recovery else
                      CloneConnection(host.device, self._connect_settings(), run.hard))
        with run.lock:
            run.connections.add(connection)
        try:
            connection.open()
        except BaseException:
            with run.lock:
                run.connections.discard(connection)
            raise
        host.connection = connection
        return connection

    def _release(self, run: _Run, host: _Host) -> None:
        connection, host.connection = host.connection, None
        if connection is None:
            return
        with run.lock:
            run.connections.discard(connection)
        connection.close()

    def _fail(self, run: _Run, host: _Host, error: str, phase: str = "Ошибка") -> None:
        host.failed = True
        host.error = error
        self._emit(run, host, state="failed", phase=phase, error=error)
        self._log(run, host, f"ошибка: {error}")

    def _pool(self, run: _Run, size: int) -> TrackedThreadPoolExecutor:
        return TrackedThreadPoolExecutor(max_workers=max(1, min(256, size)), thread_name_prefix="clone",
                                         label="Клонирование разделов", ephemeral=True)

    def _each(self, run: _Run, hosts: list[_Host], work: Callable[[_Host], None], size: int,
              always: bool = False) -> None:
        """Работа по хостам в пуле; отмена до начала - хост отменён (always - уборка, идёт и после отмены)."""
        if not hosts:
            return
        pool = self._pool(run, size)
        if not always:
            run.pool = pool
        try:
            for host in hosts:
                pool.submit(self._guard, run, host, work, always, metadata={
                    "type": "clone", "action": LABELS[run.action], "host": host.device.host,
                    "device": host.device.name})
        finally:
            pool.shutdown(wait=True)

    def _guard(self, run: _Run, host: _Host, work: Callable[[_Host], None], always: bool = False) -> None:
        if not always and (run.cancel.is_set() or run.hard.is_set()):
            self._emit(run, host, state="cancelled", phase="Отменено", percent=None)
            host.failed = True
            return
        try:
            work(host)
        except Aborted:
            host.failed = True
            self._emit(run, host, state="cancelled", phase="Отменено", percent=None)
        except RemoteError as error:
            self._fail(run, host, str(error))
        except Exception as error:  # noqa: BLE001 - ошибка хоста видна в его строке
            self._fail(run, host, f"{type(error).__name__}: {error}")

    # ------------------------------------------------------------------ анализ

    def _inspect_all(self, run: _Run) -> None:
        self._each(run, run.hosts, lambda host: self._inspect_one(run, host), int(self._threads() or 4))

    def _inspect_one(self, run: _Run, host: _Host) -> None:
        try:
            connection = self._connect(run, host)
        except RemoteError as error:
            self._fail(run, host, str(error), "Нет связи")
            return
        self._emit(run, host, state="inspecting", phase="Анализ разметки")
        data = connection.run_script(["inspect"], timeout=300)
        self.remember(host.iid, data)
        disks = data.get("disks") or []
        parts = sum(len(d.get("partitions") or []) for d in disks)
        self._emit(run, host, state="done", phase=f"Дисков: {len(disks)}, разделов: {parts}", inspect=data)
        if data.get("stale_keys"):
            self._log(run, host, "убраны забытые временные ключи: " + ", ".join(data["stale_keys"]))
        self._log(run, host, f"дисков: {len(disks)}, разделов: {parts}")
        self._release(run, host)

    # ------------------------------------------------------------------ клонирование

    def _targets(self, run: _Run) -> list[_Host]:
        return [h for h in run.hosts if h.role == "target"]

    def _clone(self, run: _Run) -> None:
        targets = self._targets(run)
        parallel = run.options["parallel"]
        dry = run.action == "dry_run"
        source = run.source
        for host in targets:
            used = {s["key"]: s["used"] if s["kind"] == "fs" else 0 for s in run.sources}
            host.bytes_total = sum(used.get(r["key"], 0) for r in host.rows if r["action"] in ACTIVE)
            host.parts = {r["key"]: {"key": r["key"], "state": "queued" if r["action"] in ACTIVE
                                     else "skipped", "percent": None, "device": r["device"]} for r in host.rows}
            self._emit(run, host, bytes_total=host.bytes_total, bytes_done=0, partitions=list(host.parts.values()),
                       transport=run.options["transport"])
        if not dry and run.image is not None:
            self._emit(run, source, state="waiting", phase="Ожидание целей")
        elif not dry:
            try:
                connection = self._connect(run, source)
                self._emit(run, source, state="preparing", phase="Подготовка источника")
                connection.install()
                connection.run_script(["lease", run.op, str(LEASE_TTL)], timeout=60)
                self._emit(run, source, state="waiting", phase="Ожидание целей")
            except (RemoteError, Aborted) as error:
                self._fail(run, source, str(error) or "Отменено", "Источник недоступен")
                for host in targets:
                    self._fail(run, host, "Источник недоступен")
                return
        try:
            for start in range(0, len(targets), parallel):
                if run.cancel.is_set() or run.hard.is_set():
                    break
                wave = targets[start:start + parallel]
                self._each(run, wave, lambda host: self._prepare_target(run, host, dry), parallel)
                if dry:
                    continue
                ready = [h for h in wave if not h.failed]
                if ready:
                    self._transfer_wave(run, ready)
                self._each(run, wave, lambda host: self._finish_target(run, host), parallel, always=True)
                for host in wave:
                    self._release(run, host)
        finally:
            if not dry and source.connection is not None:
                source.connection.run_quiet(["cleanup", run.op])
                source.connection.run_quiet(["unlease", run.op])
            if not dry and not source.failed:
                if run.cancel.is_set() or run.hard.is_set():
                    self._emit(run, source, state="cancelled", phase="Отменено")
                else:
                    sent = sum(1 for h in targets if h.done_keys)
                    self._emit(run, source, state="done", phase=f"Передано на целей: {sent}", percent=100.0)

    def _save_image(self, run: _Run) -> None:
        """Образ: поток каждого выбранного раздела источника - член архива файла образа, описание последним."""
        source = run.source
        image = run.image
        parts = [s for s in run.sources if s["kind"] == "fs"]
        source.bytes_total = sum(int(s["used"] or 0) for s in parts)
        source.rate, source.rate_at, source.rate_bytes = 0.0, 0.0, 0
        source.parts = {s["key"]: {"key": s["key"], "state": "queued", "percent": None, "device": s["path"]}
                        for s in run.sources}
        self._emit(run, source, bytes_total=source.bytes_total, bytes_done=0, partitions=list(source.parts.values()))
        written: dict[str, dict[str, Any]] = {}
        writer: images.ImageWriter | None = None
        try:
            connection = self._connect(run, source)
            self._emit(run, source, state="preparing", phase="Подготовка источника")
            connection.install()
            connection.run_script(["lease", run.op, str(LEASE_TTL)], timeout=60)
            source.leased = True
            fresh = connection.run_script(["inspect"], timeout=300)
            self.remember(source.iid, fresh)
            problem = planner.validate_against(source.inspect, fresh)
            if problem:
                raise RemoteError(problem)
            writer = images.ImageWriter(image["path"], image["owner"]).open()
            tools = source.inspect.get("tools") or {}
            compression = ("none" if run.options["compression"] == "off"
                           else "zstd" if tools.get("zstd") else "gzip" if tools.get("gzip", True) else "none")
            for index, part in enumerate(parts, 1):
                if run.cancel.is_set() or run.hard.is_set():
                    raise Aborted()
                fmt = "image" if part.get("image") else self._stream_format(run, part, [])
                name = images.stream_name(index, part, fmt, compression)
                source.parts[part["key"]].update(state="transferring", percent=0.0)
                self._emit(run, source, state="transferring", phase=f"Сохранение {part['key']}",
                           partitions=list(source.parts.values()))
                send = connection.channel(["send", _encode(self._send_params(run, part, compression, fmt))],
                                          data_out=True, name="send")
                sink = writer.sink(name)
                done_before = sum(int(s["used"] or 0) for s in parts if s["key"] in written)

                def progress(done: int, total: int, key: str = part["key"], base: int = done_before) -> None:
                    share = done * 100.0 / total if total else 0.0
                    source.parts[key].update(percent=round(min(100.0, share), 1))
                    used = int(next(s["used"] for s in parts if s["key"] == key) or 0)
                    source.bytes_done = base + (min(done, total) * used // total if total else 0)
                    _measure_rate(source)
                    self._emit(run, source, bytes_done=source.bytes_done, rate=round(source.rate),
                               partitions=list(source.parts.values()),
                               percent=round(source.bytes_done * 100.0 / source.bytes_total, 1)
                               if source.bytes_total else None)

                result = relay(send, {"file": sink}, _AnyEvent(run.cancel, run.hard), progress)
                if "file" not in result.replies:
                    raise RemoteError(result.errors.get("file") or result.source_error or "Сохранение не завершилось")
                reply = result.replies["file"]
                written[part["key"]] = {"file": name, "format": fmt, "compression": compression,
                                        "bytes": reply["bytes"], "sha256": reply["sha256"]}
                source.parts[part["key"]].update(state="done", percent=100.0)
                self._log(run, source, f"{part['key']}: сохранено {planner.size_text(reply['bytes'])} ({name})")
            writer.finish(self._manifest(run, written))
            writer = None
        except Aborted:
            self._discard_image(writer)
            self._emit(run, source, state="cancelled", phase="Отменено")
            return
        except (RemoteError, CoreError, OSError) as error:
            self._discard_image(writer)
            self._fail(run, source, str(error) or "Ошибка", "Образ не сохранён")
            return
        finally:
            if source.connection is not None:
                source.connection.run_quiet(["cleanup", run.op])
                if source.leased:
                    source.connection.run_quiet(["unlease", run.op])
                    source.leased = False
        total = sum(w["bytes"] for w in written.values())
        self._emit(run, source, state="done", phase=f"Образ сохранён: {len(written)} разд., "
                   f"{planner.size_text(total)}", percent=100.0, bytes_done=source.bytes_total,
                   partitions=list(source.parts.values()), image=str(image["path"]))

    def _manifest(self, run: _Run, written: dict[str, dict[str, Any]]) -> dict[str, Any]:
        source = run.source
        inspect = source.inspect
        disks = []
        for disk in inspect.get("disks") or []:
            parts = []
            whole = disk.get("path") in run.whole_disks
            for part in disk.get("partitions") or []:
                # Образ диска целиком хранит все его разделы (без данных - только место и тип).
                if not whole and part["key"] not in written and not part.get("swap"):
                    continue
                if not whole and part.get("swap") and not any(s["key"] == part["key"] for s in run.sources):
                    continue
                if whole and part.get("extended"):
                    continue
                record = images.partition_record(part)
                record["stream"] = written.get(part["key"])
                parts.append(record)
            if parts:
                record = {"path": disk.get("path"), "model": disk.get("model") or "", "size": disk.get("size"),
                          "table": disk.get("table"), "table_id": disk.get("table_id") or "",
                          "sector": disk.get("sector") or 512, "partitions": parts}
                if whole:
                    record["whole"] = True
                disks.append(record)
        return {"kind": images.KIND, "format": images.FORMAT,
                "created": time.strftime("%Y-%m-%dT%H:%M:%S%z"),
                "source": {"name": source.device.name or "", "host": source.device.host or "",
                           "hostname": inspect.get("hostname") or ""},
                "disks": disks}

    @staticmethod
    def _discard_image(writer: images.ImageWriter | None) -> None:
        if writer is None:
            return
        try:
            writer.discard()
        except Exception:  # noqa: BLE001 - уборка не должна скрывать исходную ошибку
            log.warning("Образ %s: временный файл не удалён", writer.path, exc_info=True)

    def _prepare_target(self, run: _Run, host: _Host, dry: bool) -> None:
        rows = [r for r in host.rows if r["action"] in ACTIVE]
        if not rows:
            self._emit(run, host, state="done", phase="Нечего переносить", percent=100.0)
            host.failed = True
            return
        if run.recovery and dry:
            self._recovery_check(run, host)
            return
        if run.recovery and not self._enter_recovery(run, host):
            return
        try:
            connection = self._connect(run, host)
        except RemoteError as error:
            self._fail(run, host, str(error), "Нет связи")
            return
        self._emit(run, host, state="inspecting", phase="Проверка разметки")
        if not dry:
            connection.install()
            connection.run_script(["lease", run.op, str(LEASE_TTL)], timeout=60)
            host.leased = True
            if run.options.get("screen"):
                self._screen_on(run, host, connection)
        fresh = connection.run_script(["inspect"], timeout=300)
        self.remember(host.iid, fresh)
        problem = planner.validate_against(host.inspect, fresh)
        if problem:
            self._fail(run, host, problem)
            if not dry:
                connection.run_quiet(["unlease", run.op])
                host.leased = False
            return
        offline = planner.offline_for(host.rows, fresh)
        if offline["shrink"] or offline["hide"]:
            if dry:
                reply = connection.run_script(["offline-prepare", _encode({"op": run.op, **offline, "dry_run": True})],
                                              timeout=300)
                for command in reply.get("commands") or []:
                    self._log(run, host, command)
            else:
                connection = self._reboot_phase(run, host, connection, offline)
                if connection is None:
                    return
        steps = planner.disk_steps(host.disk) if host.disk else planner.steps_for(host.rows)
        self._emit(run, host, state="preparing", phase="Разметка диска")
        reply = connection.run_script(["prepare", _encode({"op": run.op, "steps": steps, "dry_run": dry})],
                                      timeout=7200)
        for text in reply.get("notes") or []:
            self._log(run, host, str(text))
        host.remount = [p for p in reply.get("remount") or [] if isinstance(p, str)]
        if dry:
            for command in reply.get("commands") or []:
                self._log(run, host, command)
            self._emit(run, host, state="done", phase="Проверено: изменений не было", percent=100.0)
            return
        host.prepared = {k: v for k, v in (reply.get("rows") or {}).items() if isinstance(v, dict)}
        for row in rows:
            info = host.prepared.get(row["key"])
            if info is None:
                self._fail(run, host, f"Разметка не вернула раздел для {row['key']}")
                return
            host.parts[row["key"]].update(device=info.get("device"), state="waiting")
        self._log(run, host, "разметка готова: " + ", ".join(
            f"{k} -> {v.get('device')}" for k, v in host.prepared.items()))
        swaps = [r for r in rows if r["swap"]]
        for row in swaps:
            host.parts[row["key"]].update(state="done", percent=100.0)
            host.done_keys.append(row["key"])
        self._emit(run, host, state="waiting", phase="Ожидание передачи", partitions=list(host.parts.values()))

    # ------------------------------------------------------------------ перенос заданием DNO Recovery

    def _recovery_check(self, run: _Run, host: _Host) -> None:
        """Проверка цели без изменений для переноса заданием: разметка не изменилась, DNO Recovery годится."""
        try:
            connection = self._connect(run, host)
        except RemoteError as error:
            self._fail(run, host, str(error), "Нет связи")
            return
        self._emit(run, host, state="inspecting", phase="Проверка разметки")
        fresh = connection.run_script(["inspect"], timeout=300)
        self.remember(host.iid, fresh)
        problem = planner.validate_against(host.system_inspect, fresh)
        if problem:
            self._fail(run, host, problem)
            return
        self._emit(run, host, phase="Проверка DNO Recovery")
        state = self.recovery_jobs.recovery_check(host.iid, connection)
        if state["reason"]:
            self._fail(run, host, state["reason"], "DNO Recovery недоступен")
            return
        if state["install"]:
            self._log(run, host, "DNO Recovery на хосте нет или он устарел: задание поставит его само")
        self._log(run, host, "перенос пойдёт заданием DNO Recovery: команды разметки проверяются в Recovery "
                             "перед переносом")
        self._emit(run, host, state="done", phase="Проверено: перенос заданием DNO Recovery", percent=100.0)

    def _job_text(self, run: _Run, host: _Host) -> str:
        source = run.source.device.name or run.source.device.host if run.source is not None else ""
        if host.disk is not None and run.disk_choice is not None:
            return f"Клонирование диска {run.disk_choice['image']} с {source} целиком на {host.disk['target']}"
        bits = []
        for row in host.rows:
            if row["action"] not in ACTIVE:
                continue
            where = row["device"] if row["action"] in ("replace", "merge") else f"новый раздел на {row['disk']}"
            bits.append(f"{row['key']} -> {where}")
        text = f"Клонирование разделов с {source}: " + ", ".join(bits)
        return text if len(text) <= 300 else text[:297] + "..."

    def _enter_recovery(self, run: _Run, host: _Host) -> bool:
        """Задание DNO Recovery цели и ожидание его запроса переноса. True - Recovery цели ждёт перенос, план
        сверен с разметкой в Recovery (host.rows и host.inspect - уже по ней, соединение - канал Recovery)."""
        jobs = self.recovery_jobs
        waiter = _JobWait()
        host.job = waiter

        def accept(session: Any, request: dict[str, Any], data: dict[str, Any], mapping: dict[str, str],
                   reply: Callable[[Any, dict[str, Any]], None]) -> dict[str, Any]:
            with waiter.lock:
                if waiter.closed:
                    raise Invalid("Клонирование на этот хост отменено в программе: перенос не выполнялся")
                if waiter.event.is_set():
                    raise Busy("Перенос этого задания уже идёт")
                waiter.session, waiter.request_id = session, str(request.get("id") or "")
                waiter.inspect, waiter.mapping, waiter.reply = data, dict(mapping), reply
                waiter.event.set()
            return {"accepted": True, "total": host.bytes_total}

        def watch(kind: str, data: dict[str, Any]) -> None:
            if kind == "partitions.state" and data.get("phase"):
                self._emit(run, host, phase="Задание DNO Recovery: " + str(data["phase"]))
            elif kind == "partitions.note" and data.get("text"):
                self._log(run, host, str(data["text"]))

        active = [r for r in host.rows if r["action"] in ACTIVE]
        parts = {p.get("path"): p for d in host.system_inspect.get("disks") or [] for p in d.get("partitions") or []}
        replaced = [r["device"] for r in active if r["action"] == "replace"]
        disks = {r["disk"] for r in active if r.get("disk")}
        if host.disk is not None:
            # Диск целиком: заменяются все разделы диска цели.
            replaced = list(host.disk.get("remove") or [])
            disks.add(host.disk["target"])
        clone = {"text": self._job_text(run, host), "accept": accept, "disks": sorted(disks),
                 "partuuids": [parts[path]["partuuid"] for path in replaced if (parts.get(path) or {}).get("partuuid")]}
        self._emit(run, host, state="preparing", phase="Задание DNO Recovery: подготовка", percent=None)
        try:
            finished = jobs.dispatch_clone_job(host.iid, host.system_inspect, clone, run.owner, watch, run.hard)
        except CoreError as error:
            self._fail(run, host, str(error), "Задание DNO Recovery не передано")
            return False
        for note in finished.get("notes") or []:
            self._log(run, host, str(note))
        if not finished.get("ok"):
            self._fail(run, host, str(finished.get("error") or "Задание не передано"), "Задание DNO Recovery не передано")
            return False
        waiter.job_id = str(finished.get("job") or "")
        self._log(run, host, f"задание DNO Recovery {waiter.job_id} передано, хост перезагружается в Recovery")
        self._emit(run, host, state="rebooting", phase="Перезагрузка в DNO Recovery")
        deadline = time.monotonic() + self.recovery_window
        shown = ""
        problem = ""
        while not waiter.event.wait(self.recovery_poll):
            if run.cancel.is_set() or run.hard.is_set():
                problem = "cancelled"
            else:
                state = jobs.job_state(waiter.job_id)
                if state["state"] in JOB_OVER:
                    problem = state["error"] or {"done": "Задание закончилось без переноса"}.get(
                        state["state"], "Задание DNO Recovery не выполнено")
                elif time.monotonic() > deadline:
                    problem = "DNO Recovery не запросил перенос за %d мин" % (self.recovery_window // 60)
                else:
                    phase = jobs.agent_phase(host.iid)
                    if phase and phase != shown:
                        shown = phase
                        self._emit(run, host, phase="DNO Recovery: " + phase)
                    continue
            with waiter.lock:
                if waiter.event.is_set():
                    problem = ""
                    break
                waiter.closed = True
            jobs.forget_job(waiter.job_id)
            if problem == "cancelled":
                host.failed = True
                self._emit(run, host, state="cancelled", phase="Отменено")
                self._log(run, host, "клонирование отменено до переноса: DNO Recovery на хосте получит отказ и "
                                     "останется ждать оператора (диски не менялись)")
            else:
                self._fail(run, host, problem, "Перенос не выполнялся")
            return False
        # Recovery на связи: тот же план по его разметке (пути этой загрузки) должен совпасть с подтверждённым.
        host.recovery = waiter.session
        fresh, mapping = waiter.inspect, waiter.mapping
        if host.disk is not None:
            self._recovery_disk(run, host, fresh, mapping)
            return True
        rows = planner.plan_target(run.sources, fresh, planner.recovery_pins(host.rows, mapping), False)
        expected = [planner.row_shape(r, mapping) for r in host.rows]
        actual = [planner.row_shape(r) for r in rows]
        for old, new, row in zip(expected, actual, rows):
            if old[1] == new[1] == "shrink":
                # Сжатие: размер освобождаемого места зависит от занятого на разделе (оно меняется).
                old, new = old[:4] + old[5:8] + old[9:], new[:4] + new[5:8] + new[9:]
            if old != new:
                raise RemoteError("План в DNO Recovery не совпадает с подтверждённым (%s: %s): перенос не выполнялся"
                                  % (row["key"], row.get("reason") or "раскладка разделов другая"))
        host.rows, host.inspect = rows, fresh
        self.remember(host.iid, fresh)
        for row in rows:
            if row["key"] in host.parts:
                host.parts[row["key"]]["device"] = row["device"]
        self._log(run, host, "DNO Recovery на связи, перенос в Recovery")
        self._emit(run, host, state="inspecting", phase="DNO Recovery на связи", partitions=list(host.parts.values()))
        return True

    def _recovery_disk(self, run: _Run, host: _Host, fresh: dict[str, Any], mapping: dict[str, str]) -> None:
        """Диск целиком в DNO Recovery: раскладка по разметке этой загрузки должна совпасть с подтверждённой."""
        choice = run.disk_choice or {}
        target = mapping.get(host.disk["target"])
        if not target:
            raise RemoteError(f"В DNO Recovery нет диска {host.disk['target']}: перенос не выполнялся")
        rows, layout = planner.plan_disk(run.sources, run.source.inspect, fresh, choice["image"], target,
                                         choice["align"], choice.get("sizes"), set(choice.get("skip", ())), True)
        if layout["reason"]:
            raise RemoteError(f"Диск в DNO Recovery: {layout['reason']}: перенос не выполнялся")
        if planner.layout_shape(layout["layout"]) != planner.layout_shape(host.disk["layout"]):
            raise RemoteError("Раскладка диска в DNO Recovery не совпадает с подтверждённой: перенос не выполнялся")
        host.rows, host.inspect, host.disk = rows, fresh, layout
        self.remember(host.iid, fresh)
        self._log(run, host, f"DNO Recovery на связи, диск {target} размечается заново")
        self._emit(run, host, state="inspecting", phase="DNO Recovery на связи", partitions=list(host.parts.values()))

    def _recovery_done(self, run: _Run, host: _Host) -> None:
        """Итог переноса для Recovery задания цели: успех - Recovery возвращает хост в систему, ошибка - ждёт
        оператора."""
        waiter = host.job
        if waiter is None:
            return
        with waiter.lock:
            waiter.closed = True
            if waiter.session is None or waiter.replied or waiter.reply is None:
                return
            waiter.replied = True
        state = run.states.get(host.iid, {}).get("state")
        ok = state == "done" and not host.failed and not host.errors
        error = "" if ok else (host.error or "; ".join(host.errors)
                               or ("Клонирование отменено" if run.cancel.is_set() or run.hard.is_set()
                                   else "Перенос не выполнен"))
        try:
            waiter.reply(waiter.session, {"id": waiter.request_id + ":done", "done": True, "ok": ok, "error": error,
                                          "warnings": list(host.warnings), "title": "Клонирование разделов"})
        except Exception:  # noqa: BLE001 - Recovery узнает итог по сроку ожидания
            log.exception("Итог переноса для DNO Recovery хоста %s", host.iid)
        if self.recovery_jobs is not None:
            self.recovery_jobs.forget_job(waiter.job_id)
        if ok:
            self._emit(run, host, phase=str(run.states.get(host.iid, {}).get("phase") or "Готово")
                       + "; хост возвращается в систему")
            self._log(run, host, "DNO Recovery возвращает хост в систему")
        else:
            self._log(run, host, "DNO Recovery остаётся на хосте и ждёт оператора")

    def _reboot_phase(self, run: _Run, host: _Host, connection: CloneConnection,
                      offline: dict[str, list[dict[str, Any]]]) -> CloneConnection | None:
        """Перезагрузка цели до разметки: сжатие ext в initramfs, точки fstab без подключения.

        Ответ - новое соединение после загрузки или None (ошибка или отмена; уборку делает
        _finish_target, а без связи - страховка на цели).
        """
        self._emit(run, host, state="preparing", phase="Подготовка перезагрузки")
        reply = connection.run_script(["offline-prepare", _encode({"op": run.op, **offline})], timeout=3600)
        host.offline_pending = True
        for command in reply.get("commands") or []:
            self._log(run, host, command)
        if run.cancel.is_set() or run.hard.is_set():
            return None
        boot = str(reply.get("boot_id") or "")
        connection.run_script(["reboot"], timeout=60)
        self._log(run, host, "цель перезагружается")
        fresh = self._wait_boot(run, host, boot, "Перезагрузка цели")
        if fresh is None:
            return None
        restored = fresh.run_script(["offline-restore", _encode({"op": run.op, "boot_id": boot})], timeout=120)
        problems = [f"{r.get('uuid')}: {r.get('text')}" for r in restored.get("results") or [] if not r.get("ok")]
        if offline["shrink"] and not restored.get("hook"):
            problems.append("хук initramfs не запускался")
        if problems:
            self._fail(run, host, "Сжатие при загрузке не выполнено: " + "; ".join(problems))
            return None
        self._log(run, host, "цель загрузилась" + (", системный раздел уменьшен" if offline["shrink"] else ""))
        fresh.install()
        fresh.run_script(["lease", run.op, str(LEASE_TTL)], timeout=60)
        data = fresh.run_script(["inspect"], timeout=300)
        self.remember(host.iid, data)
        self._emit(run, host, state="preparing", phase="Цель загрузилась", inspect=data)
        return fresh

    def _wait_boot(self, run: _Run, host: _Host, boot: str, phase: str) -> CloneConnection | None:
        """Дождаться хоста с другим номером загрузки; соединение или None (не вернулся, отмена)."""
        self._release(run, host)
        self._emit(run, host, state="rebooting", phase=phase, percent=None)
        deadline = time.monotonic() + REBOOT_WINDOW
        while time.monotonic() < deadline:
            if run.hard.wait(REBOOT_POLL):
                return None
            try:
                connection = self._connect(run, host, quiet=True)
                current = str(connection.run_script(["boot-id"], timeout=60).get("boot_id") or "")
            except (RemoteError, Aborted):
                self._release(run, host)
                self._emit(run, host, phase="Ожидание хоста после перезагрузки")
                continue
            if current and current != boot:
                return connection
            self._release(run, host)
        self._fail(run, host, f"Хост не вернулся после перезагрузки за {int(REBOOT_WINDOW // 60)} мин", "Нет связи")
        if host.offline_pending:
            self._log(run, host, GUARD_NOTE)
        return None

    def _system_changes(self, run: _Run, host: _Host, done: list[str]) -> tuple[dict[str, Any], dict[str, Any]]:
        """Что finalize в DNO Recovery должен знать о системе цели после переноса.

        root - перенесённый корень системы ({uuid, fstype, device, old_uuid}; пусто - корень не переносился):
        Recovery правит /etc/fstab именно этой системы, а прежний UUID корня из его настроек мог смениться.
        boot_fix - смена UUID заменённых разделов ({"uuids": {прежний: новый}, "devices": [{device, fstype}]}):
        ссылки на прежние UUID в настройках загрузчика непереносимых разделов EFI и /boot цели заменяются
        новыми, иначе загрузчик искал бы раздел, которого больше нет."""
        rows = {r["key"]: r for r in host.rows}
        sources = {s["key"]: s for s in run.sources}
        root: dict[str, Any] = {}
        uuids: dict[str, str] = {}
        touched = set()
        for key in done:
            row, info = rows[key], host.prepared.get(key) or {}
            if row["action"] not in ("replace", "free", "shrink") or row["swap"]:
                continue
            touched.add(row.get("device") or "")
            source = sources.get(key) or {}
            if not root and info.get("uuid") and (source.get("mount") == "/" or source.get("role") == "system"):
                root = {"uuid": info["uuid"], "fstype": row["fstype"], "device": info.get("device") or row.get("device") or "",
                        "old_uuid": (row.get("old_uuid") or "") if row["action"] == "replace" else ""}
            old, new = str(row.get("old_uuid") or ""), str(info.get("uuid") or "")
            if row["action"] == "replace" and old and new and old.lower() != new.lower():
                uuids[old] = new
        devices = []
        if uuids and not host.disk:
            for disk in host.inspect.get("disks") or []:
                for part in disk.get("partitions") or []:
                    if part.get("role") in ("efi", "boot") and part.get("path") not in touched \
                            and part.get("fstype") in ("vfat", "ext2", "ext3", "ext4", "xfs", "btrfs"):
                        devices.append({"device": part["path"], "fstype": part["fstype"]})
        return root, ({"uuids": uuids, "devices": devices} if devices else {})

    def _fstab_map(self, run: _Run, host: _Host) -> dict[str, dict[str, Any]]:
        mapping: dict[str, dict[str, Any]] = {"uuid": {}, "partuuid": {}, "device": {}, "subvols": {}}
        # Номера подтомов btrfs источника: subvolid=N в копии fstab станет subvol=/путь.
        for disk in (run.source.inspect if run.source else {}).get("disks") or []:
            for part in disk.get("partitions") or []:
                ids = (part.get("btrfs") or {}).get("ids")
                if not isinstance(ids, dict) or not ids:
                    continue
                for key in ((part.get("uuid") or "").lower(),
                            "PARTUUID=" + (part.get("partuuid") or "").lower() if part.get("partuuid") else "",
                            part.get("path") or ""):
                    if key:
                        mapping["subvols"][key] = ids
        for source in run.sources:
            info = host.prepared.get(source["key"])
            if not info or not info.get("uuid"):
                continue
            if source.get("uuid"):
                mapping["uuid"][source["uuid"]] = info["uuid"]
            if source.get("partuuid") and info.get("partuuid"):
                mapping["partuuid"][source["partuuid"]] = info["partuuid"]
            if source.get("path"):
                mapping["device"][source["path"]] = "UUID=" + info["uuid"]
        if host.disk:
            # Диск восстанавливается целиком: прежних разделов цели не остаётся, ссылки ведут на диск образа.
            return mapping
        # Разделы источника, которые не переносятся, - на разделы цели с той же точкой в fstab цели (/home,
        # /var и другие, кроме заменённых: в них теперь другие данные), затем той же роли (EFI, /boot,
        # корень, swap): так копия fstab и настройки загрузчика в копии ведут на систему цели, а не на
        # разделы источника, которых у цели нет (система не загружалась дальше аварийного режима).
        replaced = {r["device"]: (host.prepared.get(r["key"]) or {}).get("uuid") or ""
                    for r in host.rows if r["action"] == "replace"}
        by_role: dict[str, str] = {}
        by_mount: dict[str, str] = {}
        for disk in host.inspect.get("disks") or []:
            for part in disk.get("partitions") or []:
                role, path, mount = part.get("role"), part.get("path"), part.get("fstab_mount") or ""
                if role in ("efi", "boot", "system", "swap") and role not in by_role:
                    by_role[role] = replaced[path] if path in replaced else part.get("uuid") or ""
                if mount and path not in replaced and part.get("uuid") and mount not in by_mount:
                    by_mount[mount] = part["uuid"]
        for disk in (run.source.inspect if run.source else {}).get("disks") or []:
            for part in disk.get("partitions") or []:
                uuid, role = part.get("uuid") or "", part.get("role")
                if not uuid or uuid in mapping["uuid"]:
                    continue
                found = by_mount.get(part.get("fstab_mount") or "") or by_role.get(role)
                if found:
                    mapping["uuid"][uuid] = found
        return mapping

    def _compression(self, run: _Run, hosts: list[_Host]) -> str:
        if run.options["compression"] == "off":
            return "none"
        everyone = [run.source.inspect] + [h.inspect for h in hosts]
        if all((i.get("tools") or {}).get("zstd") for i in everyone):
            return "zstd"
        if all((i.get("tools") or {}).get("gzip", True) for i in everyone):
            return "gzip"
        return "none"

    def _send_params(self, run: _Run, source: dict[str, Any], compression: str, fmt: str = "tar") -> dict[str, Any]:
        btrfs = source.get("btrfs") or {}
        return {"op": run.op, "key": source["key"], "device": source["path"], "fstype": source["fstype"],
                "method": "image" if source.get("image") else source["method"], "format": fmt,
                "mountpoint": (source.get("mountpoints") or [""])[0],
                "majmin": source.get("majmin") or "", "used": source["used"], "compression": compression,
                "subvolumes": btrfs.get("subvolumes") or [], "system": source.get("system")}

    def _receive_params(self, run: _Run, host: _Host, source: dict[str, Any], compression: str,
                        fmt: str = "tar") -> dict[str, Any]:
        btrfs = source.get("btrfs") or {}
        info = host.prepared[source["key"]]
        row = next((r for r in host.rows if r["key"] == source["key"]), {})
        merge = row.get("action") == "merge"
        return {"op": run.op, "key": source["key"], "device": info["device"],
                "fstype": (row.get("target_fstype") or source["fstype"]) if merge else source["fstype"],
                "image": bool(source.get("image")), "size": source["size"] if source.get("image") else 0,
                "compression": compression, "format": fmt, "merge": merge,
                "subvolumes": btrfs.get("subvolumes") or [], "readonly": btrfs.get("readonly") or [],
                "compress": btrfs.get("compress") or "", "default_subvol": "" if merge else btrfs.get("default") or "",
                "fstab_map": {} if merge else self._fstab_map(run, host),
                # Образ раздела приносит UUID источника: после приёма раздел получает UUID раздела образа
                # (восстановление) или прежний UUID цели.
                "keep_uuid": (row.get("fs_uuid") or ((row.get("old_uuid") or "") if row.get("action") == "replace"
                                                     and row.get("keep_uuid") else "")) if source.get("image") else ""}

    def _stream_format(self, run: _Run, part: dict[str, Any], hosts: list[_Host]) -> str:
        """Формат потока раздела для этих целей: образ раздела, tar или кадры btrfs (send)."""
        stream = part.get("stream") or {}
        if stream:
            return str(stream.get("format") or "tar")
        if part.get("image"):
            return "image"
        if part.get("fstype") != "btrfs" or not (part.get("btrfs") or {}).get("subvolumes"):
            return "tar"
        if part.get("method") not in ("snapshot", "ro-mount"):
            return "tar"
        if not (run.source.inspect.get("tools") or {}).get("btrfs"):
            return "tar"
        for host in hosts:
            if not (host.inspect.get("tools") or {}).get("btrfs"):
                return "tar"
            row = next((r for r in host.rows if r["key"] == part["key"]), {})
            if row.get("action") == "merge" and row.get("target_fstype") != "btrfs":
                return "tar"
        return "send"

    def _part_compression(self, run: _Run, part: dict[str, Any], compression: str) -> str:
        stream = part.get("stream") or {}
        return str(stream.get("compression") or "none") if stream else compression

    def _direct_ok(self, run: _Run, host: _Host) -> bool:
        if run.options["transport"] != "direct" or host.relay_only or run.image is not None:
            return False
        if not (run.source.inspect.get("tools") or {}).get("ssh"):
            return False
        sshd = host.inspect.get("sshd") or {}
        if sshd.get("permitrootlogin") == "no":
            return False
        files = sshd.get("authorizedkeysfile") or ".ssh/authorized_keys"
        return ".ssh/authorized_keys" in files

    def _progress(self, run: _Run, host: _Host, key: str, done: int, total: int) -> None:
        """Ход передачи раздела key на хост: объём, скорость, проценты хоста и раздела."""
        source = next(s for s in run.sources if s["key"] == key)
        used = max(1, source["used"])
        current = min(done, used)
        finished = sum(next((s["used"] for s in run.sources if s["key"] == k), 0) for k in host.done_keys)
        host.bytes_done = finished + current
        _measure_rate(host)
        percent = round(min(99.0, host.bytes_done * 100.0 / host.bytes_total), 1) if host.bytes_total else None
        host.parts[key].update(state="transferring", percent=round(min(99.0, current * 100.0 / used), 1))
        self._emit(run, host, state="transferring", phase=f"Передача {key}", percent=percent,
                   bytes_done=host.bytes_done, rate=round(host.rate), partitions=list(host.parts.values()))

    def _transfer_wave(self, run: _Run, wave: list[_Host]) -> None:
        source = run.source
        direct_hosts = [h for h in wave if self._direct_ok(run, h)]
        compression = self._compression(run, wave)
        # Формат потока каждого раздела - один на волну: его знают и источник, и цели (и jobs.json).
        formats = {part["key"]: self._stream_format(run, part, wave) for part in run.sources if part["kind"] == "fs"}
        private = b""
        if direct_hosts:
            private, public = keys.generate()
            self._authorize(run, direct_hosts, public, compression, formats)
        try:
            for index, part in enumerate(run.sources):
                if part["kind"] != "fs":
                    continue
                if run.cancel.is_set() or run.hard.is_set():
                    raise Aborted()
                hosts = [h for h in wave if not h.failed and part["key"] in h.prepared]
                if not hosts:
                    continue
                self._emit(run, source, state="transferring", phase=f"Передача {part['key']}", percent=None)
                direct = [h for h in hosts if h.authorized and not h.relay_only]
                relayed = [h for h in hosts if h not in direct]
                fmt = formats[part["key"]]
                part_compression = self._part_compression(run, part, compression)
                if direct:
                    relayed += self._direct_stream(run, index, part, direct, private, part_compression, fmt)
                if relayed:
                    self._relay_stream(run, part, relayed, part_compression, fmt)
                self._emit(run, source, state="waiting", phase="Ожидание целей")
        except Aborted:
            for host in wave:
                if not host.failed:
                    host.failed = True
                    self._emit(run, host, state="cancelled", phase="Отменено")
                    if host.connection is not None:
                        host.connection.run_quiet(["cancel", run.op])
            if source.connection is not None:
                source.connection.run_quiet(["cancel", run.op])
        finally:
            for host in direct_hosts:
                if host.authorized and host.connection is not None:
                    host.connection.run_quiet(["authorize-remove", run.op])
                    host.authorized = False

    def _authorize(self, run: _Run, hosts: list[_Host], public: str, compression: str,
                   formats: dict[str, str]) -> None:
        sources = [a for a in run.source.inspect.get("addresses") or [] if isinstance(a, str)]
        for host in hosts:
            jobs = {}
            for index, part in enumerate(run.sources):
                if part["kind"] == "fs" and part["key"] in host.prepared:
                    jobs[self._job(run, host, index)] = self._receive_params(run, host, part, compression,
                                                                             formats[part["key"]])
            expiry = keys.expiry(KEY_HOURS, (host.inspect.get("sshd") or {}).get("openssh") or "")
            try:
                host.connection.run_script(["authorize-add", _encode({
                    "op": run.op, "public": public, "sources": sources, "expiry": expiry,
                    "ttl": KEY_HOURS * 3600, "jobs": jobs})], timeout=60)
                host.authorized = True
                self._log(run, host, "временный ключ источника добавлен")
            except RemoteError as error:
                host.relay_only = True
                self._log(run, host, f"прямая передача недоступна ({error}): поток пойдёт через ядро")

    def _job(self, run: _Run, host: _Host, index: int) -> str:
        return f"t{self._targets(run).index(host)}p{index}"

    def _direct_stream(self, run: _Run, index: int, part: dict[str, Any], hosts: list[_Host], private: bytes,
                       compression: str, fmt: str) -> list[_Host]:
        """Прямой поток источник -> цели; возвращает цели, которым нужен поток через ядро."""
        source = run.source
        by_job = {self._job(run, h, index): h for h in hosts}
        settings = self._connect_settings()
        targets = [{"job": job, "host": h.device.host, "port": h.device.port or settings.ssh_port,
                    "alias": f"dno-clone-{job}", "host_key": h.connection.host_key()} for job, h in by_job.items()]
        params = dict(self._send_params(run, part, compression, fmt), targets=targets)
        channel = source.connection.channel(["send-direct", _encode(params)], name="send-direct")
        for host in hosts:
            host.parts[part["key"]].update(state="transferring", percent=0.0)
            self._emit(run, host, state="transferring", phase=f"Передача {part['key']} (напрямую)",
                       transport="direct", partitions=list(host.parts.values()))
        last = None
        retry: list[_Host] = []
        try:
            channel.start()
            channel.queue(private)
            channel.finish_input()
            while not channel.exited():
                if run.cancel.is_set() or run.hard.is_set():
                    channel.close()
                    raise Aborted()
                moved = channel.poll()
                channel.pump_send()
                if channel.progress is not None and channel.progress != last:
                    last = channel.progress
                    for host in hosts:
                        if not host.failed:
                            self._progress(run, host, part["key"], *last)
                if not moved:
                    time.sleep(0.01)
            reply = channel.result()
        except RemoteError as error:
            for host in hosts:
                self._part_failed(run, host, part["key"], f"Источник: {error}")
            return retry
        results = reply.get("targets") or {}
        for job, host in by_job.items():
            result = results.get(job) or {"ok": False, "error": "Нет итога"}
            if result.get("ok"):
                self._part_done(run, host, part["key"], result.get("reply") or {})
            elif str(result.get("error") or "").startswith("Источник не подключился"):
                host.relay_only = True
                self._log(run, host, f"{result.get('error')}: поток пойдёт через ядро")
                retry.append(host)
            else:
                self._part_failed(run, host, part["key"], str(result.get("error") or "Ошибка приёма"))
        return retry

    def _relay_stream(self, run: _Run, part: dict[str, Any], hosts: list[_Host], compression: str,
                      fmt: str) -> None:
        source = run.source
        channels = {}
        for host in hosts:
            params = self._receive_params(run, host, part, compression, fmt)
            channels[host.iid] = host.connection.channel(["receive", _encode(params)], name="receive")
            host.parts[part["key"]].update(state="transferring", percent=0.0)
            self._emit(run, host, state="transferring", phase=f"Передача {part['key']}", transport="relay",
                       partitions=list(host.parts.values()))
        send = self._image_reader(run, part) if run.image is not None else source.connection.channel(
            ["send", _encode(self._send_params(run, part, compression, fmt))], data_out=True, name="send")
        by_iid = {h.iid: h for h in hosts}

        def progress(done: int, total: int) -> None:
            for host in hosts:
                if host.iid in channels and not host.failed:
                    self._progress(run, host, part["key"], done, total)

        def dropped(iid: str, reason: str) -> None:
            self._log(run, by_iid[iid], f"{part['key']}: {reason}")

        abort = _AnyEvent(run.cancel, run.hard)
        try:
            result = relay(send, channels, abort, progress, dropped)
        except RemoteError as error:
            self._log(run, source, f"{part['key']}: {error}")
            for host in hosts:
                self._part_failed(run, host, part["key"], f"Источник: {error}")
            return
        if result.source_error:
            self._log(run, source, f"{part['key']}: {result.source_error}")
        for iid, host in by_iid.items():
            if iid in result.replies:
                self._part_done(run, host, part["key"], result.replies[iid])
            else:
                self._part_failed(run, host, part["key"], result.errors.get(iid) or result.source_error
                                  or "Передача не завершилась")

    @staticmethod
    def _image_reader(run: _Run, part: dict[str, Any]) -> images.FileSource:
        stream = part.get("stream") or {}
        name = str(stream["file"])
        offset, size = run.image["members"][name]
        return images.FileSource(run.image["path"], run.image["owner"], name, offset, size,
                                 str(stream.get("sha256") or ""), int(part.get("used") or 0))

    def _part_done(self, run: _Run, host: _Host, key: str, reply: dict[str, Any]) -> None:
        host.done_keys.append(key)
        host.parts[key].update(state="done", percent=100.0)
        if reply.get("uuid") and key in host.prepared:
            # Образ раздела: UUID появился только после приёма.
            host.prepared[key].update(uuid=reply["uuid"], partuuid=reply.get("partuuid") or "")
        for text in reply.get("warnings") or []:
            host.warnings.append(str(text))
            self._log(run, host, str(text))
        for text in reply.get("notes") or []:
            self._log(run, host, str(text))
        finished = sum(next((s["used"] for s in run.sources if s["key"] == k), 0) for k in host.done_keys)
        host.bytes_done = finished
        self._log(run, host, f"{key}: принято {planner.size_text(reply.get('bytes'))}")
        self._emit(run, host, phase=f"Принят {key}", bytes_done=host.bytes_done,
                   percent=round(min(100.0, finished * 100.0 / host.bytes_total), 1) if host.bytes_total else None,
                   partitions=list(host.parts.values()), warnings=list(host.warnings))

    def _part_failed(self, run: _Run, host: _Host, key: str, error: str) -> None:
        host.errors.append(f"{key}: {error}")
        host.parts[key].update(state="failed", percent=None)
        self._log(run, host, f"{key}: {error}")
        self._emit(run, host, partitions=list(host.parts.values()), error="; ".join(host.errors))

    def _screen_on(self, run: _Run, host: _Host, connection: CloneConnection) -> None:
        """Ход операции на экране цели: текстовая консоль с этапами (по выбору в окне)."""
        source = (run.source.device.name or run.source.device.host) if run.source is not None else ""
        reply = connection.run_quiet(["screen-on", _encode({"op": run.op, "source": source})])
        if reply and reply.get("vt"):
            host.screen = True
            self._log(run, host, f"ход показывается на экране цели (консоль {reply['vt']})")
        elif reply and reply.get("note"):
            self._log(run, host, str(reply["note"]))

    def _screen_off(self, run: _Run, host: _Host) -> None:
        """Итог на экране цели; через SCREEN_DELAY секунд экран возвращается к прежней консоли."""
        if not host.screen or host.connection is None:
            return
        host.screen = False
        if run.cancel.is_set() or run.hard.is_set():
            text = "Клонирование прервано"
        elif host.errors or host.failed:
            text = "Клонирование завершилось с ошибкой: " + ("; ".join(host.errors) or host.error or "см. журнал программы")
        else:
            text = f"Клонирование завершено, перенесено разделов: {len(host.done_keys)}"
        host.connection.run_quiet(["screen-off", _encode({"op": run.op, "text": text, "delay": SCREEN_DELAY})])

    def _finish_target(self, run: _Run, host: _Host) -> None:
        try:
            self._finish_target_work(run, host)
        finally:
            self._screen_off(run, host)
            self._recovery_done(run, host)

    def _finish_target_work(self, run: _Run, host: _Host) -> None:
        connection = host.connection
        if connection is None:
            if host.offline_pending:
                self._log(run, host, "нет связи с целью: " + GUARD_NOTE)
            return
        if not host.prepared and not host.offline_pending:
            # Разметка не дошла до разделов (например, раздел не отключился): замок цели снимается,
            # иначе следующий запуск увидел бы «Хост занят другой операцией клонирования».
            if host.leased:
                connection.run_quiet(["unlease", run.op])
                connection.run_quiet(["cleanup", run.op])
                host.leased = False
            return
        cancelled = run.cancel.is_set() or run.hard.is_set()
        undo_keys = list(host.prepared) if cancelled else [k for k in host.prepared if k not in host.done_keys]
        if undo_keys:
            self._undo(run, host, undo_keys)
        done = [] if cancelled else list(host.done_keys)
        rows = {r["key"]: r for r in host.rows}
        sources = {s["key"]: s for s in run.sources}
        target_parts = {p.get("path"): p for d in host.inspect.get("disks") or [] for p in d.get("partitions") or []}
        replace, append, swaps, failed, mounts = [], [], [], [], []
        for key in done:
            row, info = rows[key], host.prepared[key]
            compress = ((sources.get(key) or {}).get("btrfs") or {}).get("compress") or ""
            if row["action"] == "merge":
                # Файлы дописаны в прежнюю ФС: fstab цели не меняется.
                continue
            if row["swap"]:
                swaps.append({"uuid": info.get("uuid")})
            elif row["action"] == "replace":
                # mount - точка раздела в fstab цели (по ней finalize проверяет итог), source_mount - точка
                # у источника: строка этой точки занимается, если её устройства нет (UUID пересоздан прежним
                # неудачным переносом).
                item = {"old_uuid": row.get("old_uuid"), "device": row["device"], "uuid": info.get("uuid"),
                        "fstype": row["fstype"], "mount": row.get("fstab_mount") or "",
                        "source_mount": (sources.get(key) or {}).get("mount") or ""}
                # subvolid=N в строках fstab цели относились к прежнему btrfs: переводятся в пути подтомов.
                ids = ((target_parts.get(row["device"]) or {}).get("btrfs") or {}).get("ids")
                if row["fstype"] == "btrfs" and isinstance(ids, dict) and ids:
                    item["subvols"] = ids
                replace.append(item)
                mounts += list(row.get("unmount") or row.get("hide") or [])
            elif row.get("mount"):
                item = {"uuid": info.get("uuid"), "mount": row["mount"], "fstype": row["fstype"]}
                if compress and row["fstype"] == "btrfs":
                    item["compress"] = compress
                append.append(item)
                mounts.append(row["mount"])
        for row in host.rows:
            if row["action"] != "replace" or row["key"] in done:
                continue
            if row["key"] in host.prepared and row["device"] in host.restored:
                continue
            if row["key"] in host.prepared:
                # Раздел очищен, копии нет: строки fstab получат nofail.
                failed.append({"old_uuid": row.get("old_uuid"), "device": row["device"]})
            elif row.get("hide"):
                mounts += list(row["hide"])
        mounts += host.remount
        root, boot_fix = self._system_changes(run, host, done)
        if host.disk:
            # Диск восстановлен целиком: fstab системы из образа уже ведёт на его разделы (UUID те же).
            replace, append, swaps, failed = [], [], [], []
        self._emit(run, host, state="finalizing", phase="fstab цели")
        try:
            reply = connection.run_script(["finalize", _encode({
                "op": run.op, "replace": replace, "append": append, "swaps": swaps, "failed": failed,
                "unhide": True, "mount": list(dict.fromkeys(mounts)), "unlease": True,
                "root": root, "boot_fix": boot_fix})], timeout=600)
            host.offline_pending = False
            host.leased = False
            for text in reply.get("warnings") or []:
                host.warnings.append(str(text))
                self._log(run, host, str(text))
            # Данные перенесены, но раздел не подключится: это ошибка цели, а не «готово».
            for text in reply.get("problems") or []:
                host.errors.append(str(text))
                self._log(run, host, str(text))
        except RemoteError as error:
            host.errors.append(f"fstab: {error}")
        connection.run_quiet(["cleanup", run.op])
        if cancelled:
            self._emit(run, host, state="cancelled", phase="Отменено")
            return
        if host.errors:
            self._fail(run, host, "; ".join(host.errors))
            return
        if not host.done_keys and host.failed:
            return
        if any(rows[k]["action"] == "replace" and rows[k].get("reboot") for k in done):
            # Система работала без заменённых точек (например /var): службы должны увидеть новые данные.
            boot = str(connection.run_script(["boot-id"], timeout=60).get("boot_id") or "")
            connection.run_script(["reboot"], timeout=60)
            self._log(run, host, "перезагрузка после переноса")
            if self._wait_boot(run, host, boot, "Перезагрузка после переноса") is None:
                return
            self._release(run, host)
        merged = sum(1 for k in host.done_keys if rows[k]["action"] == "merge")
        phase = f"Перенесено разделов: {len(host.done_keys) - merged}" if merged < len(host.done_keys) else ""
        if merged:
            phase = (phase + ", " if phase else "") + f"скопировано файлами: {merged}"
        self._emit(run, host, state="done", phase=phase, percent=100.0,
                   bytes_done=host.bytes_total, warnings=list(host.warnings), partitions=list(host.parts.values()))
        self._log(run, host, "готово")

    def _undo(self, run: _Run, host: _Host, keys_: list[str]) -> None:
        items = [dict(host.prepared[k]) for k in keys_ if k in host.prepared]
        if items and host.connection is not None:
            reply = host.connection.run_quiet(["undo", _encode({"op": run.op, "items": items})])
            if reply and reply.get("done"):
                self._log(run, host, "убраны разделы неудавшегося переноса: " + ", ".join(reply["done"]))
            if reply and reply.get("restored"):
                host.restored += [str(d) for d in reply["restored"]]
                self._log(run, host, "возвращены из резервной копии: " + ", ".join(host.restored))

    # ------------------------------------------------------------------ отмена

    def _abort(self, run: _Run, detach: bool = False) -> None:
        run.cancel.set()
        if detach:
            run.detach.set()
        if run.action == "inspect" or detach:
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

    def client_gone(self, client_id: str) -> None:
        """Поток событий окна закрыт: анализ прекращается сразу, перенос - если окно не вернулось."""
        with self._lock:
            runs = [run for run in self._runs.values() if run.client_id == client_id]
        later = []
        for run in runs:
            if run.action == "inspect":
                self._abort(run, detach=True)
            else:
                later.append(run)
        if not later:
            return

        def check() -> None:
            with self._lock:
                self._timers.pop(client_id, None)
            if self._has_stream(client_id):
                return
            for run in later:
                self._abort(run, detach=True)

        timer = CtxTimer(CLIENT_GRACE, check)
        timer.daemon = True
        with self._lock:
            old = self._timers.pop(client_id, None)
            self._timers[client_id] = timer
        if old is not None:
            old.cancel()
        timer.start()

    def stop(self, timeout: float = 10.0) -> None:
        with self._lock:
            runs = list(self._runs.values())
            timers = list(self._timers.values())
            self._timers.clear()
        for timer in timers:
            timer.cancel()
        for run in runs:
            self._abort(run, detach=True)
        deadline = time.monotonic() + timeout
        for run in runs:
            if run.thread is not None:
                run.thread.join(max(0.0, deadline - time.monotonic()))


class _AnyEvent:
    """Событие «установлено любое из»: для насоса, который знает одно событие."""

    def __init__(self, *events: threading.Event) -> None:
        self._events = events

    def is_set(self) -> bool:
        return any(event.is_set() for event in self._events)
