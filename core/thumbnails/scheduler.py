"""Расписание захвата миниатюр по подпискам клиентов.

Клиент сообщает хосты своего списка и ширину плитки (`set_subscription`). Для каждой
пары клиент-хост, которую разрешает проверка «в сети», работает таймер: первый захват
через случайные 0..stagger_sec, дальше - интервал ±10% после каждого ответа, у одной
пары не больше одного захвата одновременно. Хост ушёл из сети - таймер снимается и
сеанс освобождается; вернулся - таймер запускается заново.

Кадр уходит событием `thumbnail.frame` без досылки: после переподключения клиент
подписывается снова и получает свежие кадры. Изменение адреса, порта, источника или
размера кадра отбрасывает ответ на прежний запрос и сразу запрашивает новый.
"""

from __future__ import annotations

import base64
import heapq
import itertools
import logging
import random
import threading
from core.context import CtxThread
import time
from collections.abc import Callable
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass, field
from typing import Any

from core.events import EventHub
from core.thumbnails.config import thumbnail_dimensions
from core.thumbnails.service import ThumbnailService
from core.thumbnails.types import ThumbnailResult, ThumbnailStatus
from core.services.pools import TrackedThreadPoolExecutor

log = logging.getLogger(__name__)

FRAME_EVENT = "thumbnail.frame"
JITTER = 0.1


@dataclass
class _Client:
    iids: set[str] = field(default_factory=set)
    icon_width: int = 64


@dataclass
class _Timer:
    client_id: str
    iid: str
    generation: int = 0
    due: float = 0.0
    pending: bool = False
    # Признаки запроса (адрес, порт, источник, размер): при смене кадр устарел.
    signature: tuple = ()


def _consumer(client_id: str) -> str:
    return f"client:{client_id}"


class ThumbnailScheduler:
    def __init__(
        self,
        service: ThumbnailService,
        hub: EventHub,
        hosts: Callable[[], list[dict[str, Any]]],
        online: Callable[[str], bool | None],
    ) -> None:
        self._service = service
        self._hub = hub
        self._hosts_source = hosts
        self._online = online
        self._lock = threading.Lock()
        self._cond = threading.Condition(self._lock)
        self._clients: dict[str, _Client] = {}
        self._timers: dict[tuple[str, str], _Timer] = {}
        self._hosts: dict[str, dict[str, Any]] = {}
        self._heap: list[tuple[float, int, str, str, int]] = []
        self._order = itertools.count()
        self._stopped = False
        self._thread: threading.Thread | None = None
        self._pool_size = 0
        self._pool = self._make_pool()

    def _make_pool(self) -> TrackedThreadPoolExecutor:
        self._pool_size = max(1, int(self._service.config.thread_count))
        return TrackedThreadPoolExecutor(
            max_workers=self._pool_size, thread_name_prefix="thumbnail", label="Миниатюры экранов"
        )

    def _resize_pool(self) -> None:
        """Новый лимит потоков - сразу: новый пул, начатые захваты дорабатывают в прежнем."""
        if self._stopped or max(1, int(self._service.config.thread_count)) == self._pool_size:
            return
        old, self._pool = self._pool, self._make_pool()
        old.shutdown(wait=False)

    def submit(self, fn: Any, *args: Any, metadata: dict[str, Any] | None = None) -> Any:
        """Захват вне таймеров (веб-сервер) в том же пуле: лимит потоков общий."""
        try:
            return self._pool.submit(fn, *args, metadata=metadata or {})
        except RuntimeError:
            # Пул только что заменён новым (смена лимита): задача уходит в новый.
            return self._pool.submit(fn, *args, metadata=metadata or {})

    # --- Управление -------------------------------------------------------------

    def start(self) -> None:
        self.hosts_changed()
        with self._lock:
            if self._thread is None:
                self._thread = CtxThread(target=self._run, name="core-thumbnails", daemon=True)
                self._thread.start()

    def stop(self) -> None:
        with self._cond:
            self._stopped = True
            self._cond.notify_all()
            thread = self._thread
        if thread is not None and thread is not threading.current_thread():
            thread.join(timeout=2)
        self._pool.shutdown(wait=False, cancel_futures=True)

    def set_subscription(self, client_id: str, iids: list[str], icon_width: int) -> int:
        """Заменить хосты и ширину плитки клиента; вернуть число подписанных хостов."""
        released: list[str] = []
        with self._cond:
            client = self._clients.setdefault(client_id, _Client())
            width_changed = client.icon_width != icon_width
            client.iids = set(iids)
            client.icon_width = icon_width
            for key in [k for k in self._timers if k[0] == client_id and k[1] not in client.iids]:
                del self._timers[key]
                released.append(key[1])
            self._reconcile_locked(client_id, invalidate=width_changed)
            self._cond.notify()
        for iid in released:
            self._service.release(iid, _consumer(client_id))
        return len(set(iids))

    def drop_client(self, client_id: str) -> None:
        """Поток событий клиента закрыт: его таймеры и сеансы снимаются."""
        with self._cond:
            self._clients.pop(client_id, None)
            for key in [k for k in self._timers if k[0] == client_id]:
                del self._timers[key]
        self._service.release_consumer(_consumer(client_id))

    def online_changed(self, iid: str, online: bool | None) -> None:
        """Смена «в сети» хоста: запустить или снять его таймеры."""
        with self._cond:
            for client_id in list(self._clients):
                self._reconcile_locked(client_id)
            self._cond.notify()
        if online is not True and self._service.config.require_online:
            for client_id in list(self._clients):
                self._service.release(iid, _consumer(client_id))

    def hosts_changed(self) -> None:
        hosts = {h["iid"]: h for h in self._hosts_source() if h.get("iid")}
        with self._cond:
            self._hosts = hosts
            for client_id in list(self._clients):
                self._reconcile_locked(client_id)
            self._cond.notify()

    def settings_changed(self) -> None:
        """Интервал - со следующих захватов, размер, лимит потоков и проверка «в сети» - сразу."""
        with self._cond:
            self._resize_pool()
            for client_id in list(self._clients):
                self._reconcile_locked(client_id, reschedule=True)
            self._cond.notify()

    # --- Таймеры ------------------------------------------------------------------

    def _allowed(self, iid: str) -> bool:
        if iid not in self._hosts:
            return False
        return not self._service.config.require_online or self._online(iid) is True

    def _signature(self, client_id: str, iid: str) -> tuple:
        host = self._hosts.get(iid, {})
        config = self._service.config
        width, height = thumbnail_dimensions(config, self._clients[client_id].icon_width)
        return (host.get("host"), host.get("vnc_port"), self._service.effective_backend(host), width, height,
                config.format, config.quality, config.compression)

    def _interval(self) -> float:
        base = float(self._service.config.interval_sec)
        return base * random.uniform(1 - JITTER, 1 + JITTER)

    def _schedule(self, timer: _Timer, due: float) -> None:
        timer.due = due
        heapq.heappush(self._heap, (due, next(self._order), timer.client_id, timer.iid, timer.generation))

    def _reconcile_locked(self, client_id: str, *, invalidate: bool = False, reschedule: bool = False) -> None:
        client = self._clients.get(client_id)
        if client is None:
            return
        now = time.monotonic()
        stagger = max(0.0, float(self._service.config.stagger_sec))
        for iid in client.iids:
            key = (client_id, iid)
            timer = self._timers.get(key)
            if not self._allowed(iid):
                if timer is not None:
                    del self._timers[key]
                continue
            signature = self._signature(client_id, iid)
            if timer is None:
                timer = _Timer(client_id, iid, signature=signature)
                self._timers[key] = timer
                self._schedule(timer, now + random.uniform(0, stagger))
                continue
            if invalidate or signature != timer.signature:
                # Прежний запрос устарел: его ответ отбрасывается, новый - сразу.
                timer.generation += 1
                timer.signature = signature
                if not timer.pending:
                    self._schedule(timer, now)
            elif reschedule and not timer.pending:
                self._schedule(timer, now + self._interval())

    def _run(self) -> None:
        try:
            while True:
                due_timers: list[tuple[str, str, int, dict[str, Any], int, bool]] = []
                with self._cond:
                    if self._stopped:
                        return
                    now = time.monotonic()
                    while self._heap and self._heap[0][0] <= now:
                        due, _order, client_id, iid, generation = heapq.heappop(self._heap)
                        timer = self._timers.get((client_id, iid))
                        if timer is None or timer.generation != generation or timer.due != due or timer.pending:
                            continue
                        timer.pending = True
                        client = self._clients[client_id]
                        due_timers.append((client_id, iid, generation, dict(self._hosts[iid]),
                                           client.icon_width, self._online(iid) is True))
                    if not due_timers:
                        timeout = 1.0
                        if self._heap:
                            timeout = min(timeout, self._heap[0][0] - now)
                        self._cond.wait(max(0.0, timeout))
                        continue
                for item in due_timers:
                    try:
                        self.submit(self._capture, *item, metadata={
                            "type": "thumbnail", "host": item[3].get("host"), "device": item[3].get("name"),
                            "backend": item[3].get("thumbnail_backend") or self._service.config.backend})
                    except RuntimeError:
                        return
        except Exception:  # noqa: BLE001 - без планировщика миниатюры застыли бы молча
            log.exception("Миниатюры: сбой планировщика")

    def _capture(self, client_id: str, iid: str, generation: int, host: dict[str, Any], icon_width: int,
                 online: bool) -> None:
        width, height = thumbnail_dimensions(self._service.config, icon_width)
        try:
            result = self._service.get_thumbnail(host, width, height, online=online, consumer=_consumer(client_id))
        except Exception:  # noqa: BLE001 - ошибка захвата не останавливает таймер
            log.warning("Миниатюры: сбой захвата iid=%s", iid, exc_info=True)
            result = ThumbnailResult(error_code="capture_failed")
        publish = False
        with self._cond:
            timer = self._timers.get((client_id, iid))
            if timer is None:
                release = True
            else:
                release = False
                timer.pending = False
                if timer.generation != generation:
                    self._schedule(timer, time.monotonic())
                else:
                    publish = result.status != ThumbnailStatus.CANCELLED
                    self._schedule(timer, time.monotonic() + self._interval())
                self._cond.notify()
        if release:
            # Подписка снята, пока шёл захват: сеанс не должен ожить.
            self._service.release(iid, _consumer(client_id))
        if publish:
            self._hub.publish_volatile(FRAME_EVENT, {
                "client_id": client_id,
                "iid": iid,
                "status": result.status.value,
                "backend": result.backend,
                "error_code": result.error_code,
                "mime": result.mime,
                "data": base64.b64encode(result.data).decode("ascii") if result.data else None,
            })
