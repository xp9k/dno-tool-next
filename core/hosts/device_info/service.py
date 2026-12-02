"""Сбор сведений карточки устройства в ядре: запросы окон, общий сбор и кэш снимков.

Окно карточки запрашивает сбор (`start`), получает разделы и ход событиями и
отказывается от сбора (`release`); сбор отменяется, когда от него отказались все
окна. Одинаковые запросы (хост, настройки подключения, разделы, профиль) делят один
сбор. Готовый снимок без сырого вывода попадает в кэш (32 последних по хосту и
настройкам). События (у всех `request_id` и `iid`):

- `device_info.progress` {done, total, message};
- `device_info.category` {name, category} - готовый раздел (формат category_data);
- `device_info.finished` {snapshot} - итоговый снимок (формат snapshot_data).
"""

from __future__ import annotations

import copy
import hashlib
import json
import threading
from core.context import CtxThread
from collections import OrderedDict
from dataclasses import replace
from datetime import datetime, timezone
from typing import Any, Callable

from core.errors import Invalid, NotFound
from core.hosts.device_info.catalog import (
    BRIEF_CATEGORIES,
    CATEGORY_ICONS,
    HARDWARE_CATEGORIES,
    INFO_CATEGORIES,
    TREE_GROUPS,
)
from core.hosts.device_info.types import (
    GOOD_STATUSES,
    DeviceInfoSnapshot,
    InfoStatus,
    category_data,
    snapshot_data,
    snapshot_from_data,
)

PROGRESS_EVENT = "device_info.progress"
CATEGORY_EVENT = "device_info.category"
FINISHED_EVENT = "device_info.finished"
CACHE_SIZE = 32


def catalog() -> dict[str, Any]:
    """Разделы для окна: группы дерева, значки, колонки, полный и краткий профили."""
    return {
        "groups": [[group, list(names)] for group, names in TREE_GROUPS.items()],
        "icons": dict(CATEGORY_ICONS),
        "columns": {name: list(spec.get("table_columns") or ("Свойство", "Значение"))
                    for name, spec in INFO_CATEGORIES.items()},
        "full": list(INFO_CATEGORIES),
        "brief": list(BRIEF_CATEGORIES),
    }


def fresh(snapshot: DeviceInfoSnapshot, names: tuple[str, ...]) -> bool:
    """Свежесть кэша: железо - 5 минут, остальное - 30 с, только хорошие разделы."""
    now = datetime.now(timezone.utc)
    for name in names:
        category = snapshot.categories.get(name)
        if category is None or category.status not in GOOD_STATUSES:
            return False
        age = (now - datetime.fromisoformat(category.timestamp)).total_seconds()
        if age > (300 if name in HARDWARE_CATEGORIES else 30):
            return False
    return True


class _Job:
    def __init__(self, key: tuple, collector: Any, iid: str) -> None:
        self.key = key
        self.collector = collector
        self.iid = iid
        self.request_id = collector.snapshot.request_id
        self.consumers: set[str] = set()
        self.thread: threading.Thread | None = None


class DeviceInfoService:
    def __init__(self, publish: Callable[[str, dict], Any], hosts: Callable[[str], dict],
                 settings_document: Callable[[], dict], credentials_state: Callable[[], Any] | None = None) -> None:
        self._publish = publish
        self._hosts = hosts
        self._settings = settings_document
        # Признак учётных данных хостов (CredentialStore.signature): их правка - другой ключ кэша.
        self._credentials_state = credentials_state or (lambda: None)
        self._lock = threading.Lock()
        self._jobs: dict[tuple, _Job] = {}
        self._by_request: dict[str, _Job] = {}
        self._cache: OrderedDict[tuple, DeviceInfoSnapshot] = OrderedDict()
        self._stopped = False

    # --- Подпись подключения ----------------------------------------------------------

    def _device(self, iid: str):
        from core.commands.device import Device

        try:
            host = self._hosts(iid)
        except Exception:  # noqa: BLE001 - хоста нет в списке
            raise NotFound("Хост не найден") from None
        return host, Device.from_host(host)

    def _ssh_port(self) -> int:
        ssh = self._settings().get("ssh") if isinstance(self._settings().get("ssh"), dict) else {}
        port = ssh.get("port")
        return port if isinstance(port, int) and 0 < port < 65536 else 22

    def signature(self, iid: str) -> tuple:
        """Ключ кэша без секретов: адрес, порт и хэш настроек подключения хоста."""
        host, device = self._device(iid)
        document = self._settings()
        settings = json.dumps({"ssh": document.get("ssh"), "credentials": self._credentials_state(),
                               "credential": device.credential_iid, "sudo": device.use_sudo,
                               "locale": device.locale}, sort_keys=True, ensure_ascii=False, default=str)
        digest = hashlib.sha256(settings.encode("utf-8")).hexdigest()
        return "local", iid, device.host, device.port or self._ssh_port(), digest

    # --- API ---------------------------------------------------------------------------

    def cached(self, iid: str) -> dict[str, Any]:
        key = self.signature(iid)
        with self._lock:
            snapshot = self._cache.get(key)
            if snapshot is not None:
                self._cache.move_to_end(key)
                snapshot = copy.deepcopy(snapshot)
        if snapshot is None:
            return {"snapshot": None, "fresh": False}
        return {"snapshot": snapshot_data(snapshot), "fresh": fresh(snapshot, snapshot.expected_categories)}

    def endpoint(self, iid: str) -> str:
        _host, device = self._device(iid)
        return f"{device.host}:{device.port or self._ssh_port()}"

    def remember_external(self, ref: str, data: dict[str, Any]) -> None:
        """Готовый снимок, собранный не этим ядром (хост удалённой ноды): в кэш для сравнения."""
        try:
            snapshot = snapshot_from_data(data)
        except ValueError:
            return
        if not snapshot.finished_at or snapshot.status == InfoStatus.CANCELLED:
            return
        with self._lock:
            key = ("node", ref)
            self._cache[key] = snapshot
            self._cache.move_to_end(key)
            while len(self._cache) > CACHE_SIZE:
                self._cache.popitem(last=False)

    def snapshots(self) -> list[dict[str, Any]]:
        """Снимки в кэше (для сравнения)."""
        with self._lock:
            items = [copy.deepcopy(s) for s in self._cache.values()]
        return [snapshot_data(s) for s in items]

    def start(self, client_id: str, iid: str, profile: str, names: list[str] | None,
              on_request: Callable[[str], None] | None = None) -> dict[str, Any]:
        """Запустить или присоединиться к сбору; on_request получает request_id до первых событий."""
        from core.hosts.device_info.collector import DeviceInfoCollector

        if profile not in ("full", "brief", "section"):
            raise Invalid("Неизвестный профиль")
        chosen = tuple(names) if names else (tuple(INFO_CATEGORIES) if profile == "full" else tuple(BRIEF_CATEGORIES))
        if any(name not in INFO_CATEGORIES for name in chosen):
            raise Invalid("Неизвестный раздел")
        host, device = self._device(iid)
        key = (*self.signature(iid), chosen, profile)
        with self._lock:
            if self._stopped:
                raise Invalid("Ядро завершается")
            job = self._jobs.get(key)
            if job is None:
                snapshot = DeviceInfoSnapshot(
                    ("local", iid), device.name, device.host, "Локальный экземпляр", "ssh",
                    f"{device.host}:{device.port or self._ssh_port()}", profile=profile, expected_categories=chosen,
                )
                collector = DeviceInfoCollector(
                    device, {name: INFO_CATEGORIES[name] for name in chosen}, snapshot,
                    on_category=lambda request_id, category, iid=iid: self._publish(
                        CATEGORY_EVENT, {"request_id": request_id, "iid": iid, "name": category.name,
                                         "category": category_data(category)}),
                    on_progress=lambda request_id, done, total, message, iid=iid: self._publish(
                        PROGRESS_EVENT, {"request_id": request_id, "iid": iid, "done": done, "total": total,
                                         "message": message}),
                )
                job = _Job(key, collector, iid)
                self._jobs[key] = job
                self._by_request[job.request_id] = job
                job.thread = CtxThread(target=self._run, args=(job,), daemon=True, name="device-info")
                start_thread = True
            else:
                start_thread = False
            job.consumers.add(client_id)
            initial = job.collector.snapshot_copy()
        if on_request is not None:
            on_request(job.request_id)
        if start_thread:
            job.thread.start()
        initial.status = InfoStatus.CONNECTING
        return {"request_id": job.request_id, "snapshot": snapshot_data(initial)}

    def release(self, request_id: str, client_id: str) -> bool:
        """Окно отказалось от сбора: без потребителей сбор отменяется."""
        with self._lock:
            job = self._by_request.get(request_id)
            if job is None:
                return False
            job.consumers.discard(client_id)
            abort = not job.consumers
        if abort:
            job.collector.abort()
        return True

    def release_client(self, client_id: str) -> None:
        with self._lock:
            requests = [job.request_id for job in self._by_request.values() if client_id in job.consumers]
        for request_id in requests:
            self.release(request_id, client_id)

    def report(self, body: dict[str, Any], owner: Any = None) -> dict[str, Any]:
        """Отчёт выбранного формата в файл (атомарная замена)."""
        from core.hosts.device_info.export import serialize_report, write_report

        path = str(body.get("path") or "")
        fmt = str(body.get("format") or "txt")
        names = body.get("names")
        if not path:
            raise Invalid("Нужен путь файла")
        try:
            snapshot = snapshot_from_data(body.get("snapshot"))
            text = serialize_report(snapshot, format=fmt, names=set(names) if isinstance(names, list) else None)
        except ValueError as error:
            raise Invalid(str(error)) from None
        write_report(path, text, owner)
        return {"path": path}

    @staticmethod
    def compare(body: dict[str, Any]) -> dict[str, Any]:
        from core.hosts.device_info.compare import compare_snapshots

        try:
            previous = snapshot_from_data(body.get("previous"))
            current = snapshot_from_data(body.get("current"))
        except ValueError as error:
            raise Invalid(str(error)) from None
        return {"rows": [list(row) for row in compare_snapshots(previous, current)]}

    def stop(self) -> None:
        with self._lock:
            self._stopped = True
            jobs = list(self._jobs.values())
        for job in jobs:
            job.collector.abort()

    # --- Сбор ----------------------------------------------------------------------------

    def _run(self, job: _Job) -> None:
        try:
            snapshot = job.collector.run()
        except Exception:  # noqa: BLE001 - сбор сам приводит ошибки к диагностике
            snapshot = job.collector.snapshot_copy()
            snapshot.finish(transport_ok=False)
        with self._lock:
            self._jobs.pop(job.key, None)
            self._by_request.pop(job.request_id, None)
            if snapshot.finished_at and snapshot.status != InfoStatus.CANCELLED:
                # Снимки не объединяются: неполный новый не делает старые данные свежими.
                safe = copy.deepcopy(snapshot)
                safe.categories = {
                    name: replace(cat, commands=tuple(replace(cmd, stdout="", stderr="") for cmd in cat.commands))
                    for name, cat in safe.categories.items()
                }
                cache_key = job.key[:-2]
                self._cache[cache_key] = safe
                self._cache.move_to_end(cache_key)
                while len(self._cache) > CACHE_SIZE:
                    self._cache.popitem(last=False)
        self._publish(FINISHED_EVENT, {"request_id": job.request_id, "iid": job.iid,
                                       "snapshot": snapshot_data(snapshot)})
