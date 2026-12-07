"""Учёт пулов потоков ядра для мониторинга ресурсов.

`TrackedThreadPoolExecutor` запоминает функцию и метаданные каждой задачи и считает
занятые, ожидающие и завершённые задачи; живые пулы находятся в общем реестре.
Источники, не являющиеся пулами Python (например, проверка доступности), регистрируются
через `register_pool` и отдают снимок в том же формате. Монитор опрашивает
`pools_snapshot()`, Qt и сигналы не нужны.
"""

from __future__ import annotations

import contextvars
import re
import threading
import time
from collections import Counter
from concurrent.futures import Future, ThreadPoolExecutor
from dataclasses import dataclass, field
from typing import Any, Protocol

from core import context


@dataclass
class TrackedTask:
    """Поставленная задача для монитора."""

    fn_name: str
    metadata: dict[str, Any] = field(default_factory=dict)
    created_at: float = field(default_factory=time.time)
    started_at: float | None = None
    completed_at: float | None = None
    state: str = "pending"  # pending | running | completed | failed | cancelled


class TrackedThreadPoolExecutor(ThreadPoolExecutor):
    """ThreadPoolExecutor с учётом занятых и ожидающих задач и их метаданных."""

    _REGISTRY_LOCK = threading.Lock()
    _REGISTRY: set["TrackedThreadPoolExecutor"] = set()

    @classmethod
    def get_all_tracked_pools(cls, owner: str | None = None) -> list["TrackedThreadPoolExecutor"]:
        with cls._REGISTRY_LOCK:
            pools = list(cls._REGISTRY)
        return [pool for pool in pools if owner is None or pool.owner == owner]

    def __init__(self, max_workers: int | None = None, thread_name_prefix: str = "tracked", label: str = "",
                 ephemeral: bool = False, source: str = "application") -> None:
        super().__init__(max_workers=max_workers or 1, thread_name_prefix=thread_name_prefix)
        self._label = label or thread_name_prefix
        self._ephemeral = ephemeral
        self._source = source
        # Runtime, которому принадлежит пул: монитор пользователя видит только свои пулы.
        self.owner = context.current_or_none().id if context.current_or_none() is not None else context.default().id
        self._lock = threading.Lock()
        self._tasks: dict[Future, TrackedTask] = {}
        self._stats = {"submitted": 0, "completed": 0, "failed": 0, "cancelled": 0}
        with TrackedThreadPoolExecutor._REGISTRY_LOCK:
            TrackedThreadPoolExecutor._REGISTRY.add(self)

    @property
    def label(self) -> str:
        return self._label

    @property
    def ephemeral(self) -> bool:
        return self._ephemeral

    def submit(self, fn, *args, metadata=None, **kwargs) -> Future:  # type: ignore[override]
        fn_name = getattr(fn, "__name__", None) or getattr(fn, "__qualname__", None) or repr(fn)
        info = dict(metadata or {})
        info.setdefault("source", self._source)
        task = TrackedTask(fn_name=fn_name, metadata=info)
        # Задача выполняется в контексте runtime, который её поставил (настройки, ключи, секреты).
        future = super().submit(contextvars.copy_context().run, self._wrap, fn, task, *args, **kwargs)
        with self._lock:
            self._tasks[future] = task
            self._stats["submitted"] += 1
        future.add_done_callback(self._on_done)
        return future

    def _wrap(self, fn, task: TrackedTask, *args, **kwargs):
        with self._lock:
            task.started_at = time.time()
            task.state = "running"
        try:
            return fn(*args, **kwargs)
        finally:
            with self._lock:
                task.completed_at = time.time()

    def _on_done(self, future: Future) -> None:
        with self._lock:
            task = self._tasks.pop(future, None)
            if task is None:
                return
            task.completed_at = time.time()
            # Счётчики хранят историю, но не сами Future, результаты и исключения.
            if future.cancelled():
                task.state = "cancelled"
                self._stats["cancelled"] += 1
            elif future.exception() is not None:
                task.state = "failed"
                self._stats["failed"] += 1
            else:
                task.state = "completed"
                self._stats["completed"] += 1
        self._unregister_if_drained()

    def _unregister_if_drained(self) -> None:
        # Блокировки задач и реестра не держатся вместе; выполняющиеся задачи
        # остаются на учёте и после shutdown(wait=False).
        with self._lock:
            drained = self._shutdown and not self._tasks
        if drained:
            with TrackedThreadPoolExecutor._REGISTRY_LOCK:
                TrackedThreadPoolExecutor._REGISTRY.discard(self)

    def get_snapshot(self) -> dict[str, Any]:
        """Нагрузка, счётчики и задачи под одной блокировкой."""
        with self._lock:
            now = time.time()
            tasks = [
                {
                    "task_id": str(id(future)),
                    "fn": task.fn_name,
                    "metadata": dict(task.metadata),
                    "state": task.state,
                    "duration": max(0.0, now - (task.started_at if task.started_at is not None else task.created_at)),
                }
                for future, task in self._tasks.items()
                if task.state in ("running", "pending")
            ]
            tasks.sort(key=lambda item: (item["state"] != "running", -item["duration"]))
            stats = {
                "label": self._label,
                "max_workers": self._max_workers,
                "active": sum(item["state"] == "running" for item in tasks),
                "pending": sum(item["state"] == "pending" for item in tasks),
                **self._stats,
                "total_tasks": self._stats["submitted"],
            }
            return {"stats": stats, "tasks": tasks}

    def shutdown(self, wait: bool = True, *, cancel_futures: bool = False) -> None:
        try:
            super().shutdown(wait=wait, cancel_futures=cancel_futures)
        finally:
            self._unregister_if_drained()

    def __exit__(self, exc_type, exc_val, exc_tb):
        try:
            return super().__exit__(exc_type, exc_val, exc_tb)
        finally:
            with TrackedThreadPoolExecutor._REGISTRY_LOCK:
                TrackedThreadPoolExecutor._REGISTRY.discard(self)


class SnapshotSource(Protocol):
    @property
    def label(self) -> str: ...

    def get_snapshot(self) -> dict[str, Any]: ...


_sources_lock = threading.Lock()
_sources: list[Any] = []
_source_owners: dict[int, str] = {}


def register_pool(source: Any, owner: str | None = None) -> None:
    """Источник снимка (не пул Python); владелец - runtime, по умолчанию текущий."""
    ctx = context.current_or_none()
    with _sources_lock:
        if source not in _sources:
            _sources.append(source)
        _source_owners[id(source)] = owner or (ctx.id if ctx is not None else context.default().id)


def unregister_pool(source: Any) -> None:
    with _sources_lock:
        if source in _sources:
            _sources.remove(source)
        _source_owners.pop(id(source), None)


def registered_pools(owner: str | None = None) -> tuple[Any, ...]:
    with _sources_lock:
        return tuple(item for item in _sources
                     if owner is None or _source_owners.get(id(item)) == owner)


def process_thread_summary() -> tuple[int, str]:
    """Число потоков ОС процесса ядра и разбивка потоков Python по префиксу имени."""
    import psutil

    prefixes = Counter(re.sub(r"[-_]?\d+.*$", "", thread.name) or thread.name for thread in threading.enumerate())
    lines = [f"{name}: {count}" for name, count in sorted(prefixes.items())]
    return psutil.Process().num_threads(), "\n".join(lines)


# --- Названия операций ---------------------------------------------------------------------

_TYPE_LABELS = {
    "host_ping": "Проверка доступности",
    "thumbnail": "Миниатюра",
    "veyon_thumbnail": "Миниатюра",
    "node_thumbnail": "Миниатюра ноды",
    "command": "Команда",
    "diagnostics": "Диагностика",
    "snapshots": "Снимки ФС",
    "clone": "Клонирование разделов",
    "key_install": "SSH-ключ",
    "vnc_install": "Установка VNC",
    "service_install": "Установка сервиса",
    "veyon_feature": "Действие Veyon",
    "ping": "Пинг (скан)",
    "names": "Имена",
    "ports": "Пробы портов",
    "finish": "Анализ",
    "port_probe": "Проба порта",
    "node_veyon_feature": "Действие Veyon (нода)",
    "node_host_crud": "Хост на ноде",
    "node_status": "Статус ноды",
    "node_release": "Освобождение миниатюр",
    "node_info": "Сведения о хосте (нода)",
    "host_info": "Сведения о хосте",
    "node_owner_status": "Проверка доступности",
    "node_feature": "Действие Veyon",
    "host_info_ping": "Проверка доступности",
    "node_command_control": "Команда на ноде",
    "node_vnc_url": "Удалённый экран ноды",
    "vnc_screens": "Мониторы хоста для окна VNC",
    "veyon_status": "Статус Veyon",
    "camera_ping": "Проверка камеры",
    "thumbnail_release": "Освобождение миниатюр",
    "thumbnail_housekeeping": "Обслуживание миниатюр",
    "media_probe": "Анализ медиафайла",
    "ansible_preview": "Разбор Ansible",
    "web_server_settings": "Управление веб-сервером",
    "web_ldap_check": "Проверка входа LDAP",
    "node_server_settings": "Управление сервером нод",
    "topology_probe": "Поиск хоста (карта сети)",
    "topology_trace": "Трассировка (карта сети)",
    "topology_identify": "Тип оборудования (карта сети)",
    "topology_names": "Имена (карта сети)",
}

_TYPE_LABELS_WEB = {
    "web_scan": "Сканирование TCP-портов",
    "web_ping": "Проверка доступности (ICMP)",
    "web_camera_preview": "Просмотр камер",
    "web_camera_snapshot": "Получение кадра камеры",
    "web_resources": "Мониторинг ресурсов",
    "web_veyon_restart": "Перезапуск сервиса Veyon",
    "web_device_info": "Сбор сведений об устройстве",
    "web_terminal": "SSH-терминал",
    "web_files": "Файловая операция SFTP",
    "web_files_transfer": "Передача файла SFTP",
    "web_highlight": "Подсветка команд",
    "web_command": "Команда",
    "web_thumbnail": "Миниатюра",
    "web_status": "Проверка доступности",
    "web_power": "Управление питанием",
    "web_veyon_feature": "Действие Veyon",
    "web_job": "Задание",
    "web_rfb": "Удалённый экран",
    "node_thumbnail": "Миниатюра ноды",
}

_FEATURE_LABELS = {
    "lock": "Блокировка экрана",
    "unlock": "Разблокировка экрана",
    "lock_input": "Блокировка ввода",
    "unlock_input": "Разблокировка ввода",
    "ssh_lock": "Блокировка экрана (SSH)",
    "ssh_unlock": "Разблокировка экрана (SSH)",
    "ssh_lock_input": "Блокировка ввода (SSH)",
    "ssh_unlock_input": "Разблокировка ввода (SSH)",
    "power_on": "Включение",
    "powerdown": "Выключение",
    "reboot": "Перезагрузка",
    "logoff": "Завершение сеанса",
    "logoff_webapi": "Завершение сеанса (Veyon)",
    "login": "Вход в систему",
    "login_ssh": "Вход в систему (SSH)",
    "website": "Открытие сайта",
    "start_app": "Запуск приложения",
    "message": "Отправка сообщения",
}

_SOURCE_LABELS = {"application": "Приложение", "web": "Веб", "nodes": "Ноды"}


def task_label(fn: str, metadata: dict[str, Any]) -> str:
    """Действие без адресата: хост и нода выводятся отдельно."""
    mtype = str(metadata.get("type") or "")
    feature = str(metadata.get("feature") or "")
    fallback = {
        "_resources": "Мониторинг ресурсов",
        "_camera_snapshot": "Получение кадра камеры",
        "system_probe": "Проверка доступности (ICMP)",
        "tcp_probe": "Проверка TCP-порта",
        "_decode": "Просмотр камер",
    }.get(fn.rsplit(".", 1)[-1], "Фоновая операция")
    type_label = _TYPE_LABELS.get(mtype, _TYPE_LABELS_WEB.get(mtype, fallback))
    if mtype == "port_probe" and metadata.get("port") is not None:
        return f"{type_label} · {metadata['port']}"
    if mtype == "node_release" and metadata.get("count") is not None:
        return f"{type_label} ({metadata['count']})"
    action = metadata.get("action")
    prefix = action if isinstance(action, str) and action else _FEATURE_LABELS.get(feature, type_label)
    backend = metadata.get("backend")
    if backend in ("veyon", "vnc"):
        prefix += f" [{backend.upper()}]"
    return prefix


def task_target(metadata: dict[str, Any]) -> str:
    """Имя и адрес хоста вместе с явно заданной нодой."""
    device, host = metadata.get("device"), metadata.get("host")
    target = f"{device} ({host})" if device and host and device != host else device or host
    node = metadata.get("node") or metadata.get("node_iid")
    return " · ".join(str(value) for value in (target, node) if value) or "-"


def source_label(metadata: dict[str, Any]) -> str:
    return _SOURCE_LABELS.get(metadata.get("source"), "Не указан")


def pools_snapshot(owner: str | None = None) -> dict[str, Any]:
    """Пулы ядра (или одного runtime) с задачами в виде для окна: подписи считаются здесь же."""
    entries = [*TrackedThreadPoolExecutor.get_all_tracked_pools(owner), *registered_pools(owner)]
    pools = []
    for pool in sorted(set(entries), key=lambda item: (item.label, id(item))):
        try:
            snapshot = pool.get_snapshot()
        except Exception:  # noqa: BLE001 - ошибка одного пула не скрывает другие
            continue
        tasks = [{
            "task_id": task.get("task_id", ""),
            "label": task_label(str(task.get("fn", "?")), task.get("metadata") or {}),
            "target": task_target(task.get("metadata") or {}),
            "source": source_label(task.get("metadata") or {}),
            "state": task.get("state", ""),
            "duration": task.get("duration", task.get("waiting_time")),
        } for task in snapshot.get("tasks", [])]
        pools.append({"key": str(id(pool)), "title": pool.label, "stats": snapshot.get("stats", {}), "tasks": tasks})
    threads, breakdown = process_thread_summary()
    return {"pools": pools, "threads": threads, "thread_breakdown": breakdown,
            "source_labels": list(_SOURCE_LABELS.values())}
