"""Статусы доступности хостов.

Один поток-планировщик с кучей сроков вместо таймера на каждый хост. Сами проверки идут через общий
`ReachabilityProber` (неблокирующий connect, лимит соединений из настроек).

Поведение сохранено: интервал `network.ping_interval` с джиттером ±10%, первая
проверка через 0..3 с, у одного хоста не больше одной проверки одновременно,
очереди `host_ping:online`/`host_ping:offline` по последнему статусу.

Изменения статусов копятся и публикуются событием `status.changed` не чаще раза
в `FLUSH_INTERVAL_SEC`, одним списком.
"""

from __future__ import annotations

import heapq
import itertools
import logging
import random
import threading
from core.context import CtxThread
import time
from concurrent.futures import Future
from collections.abc import Callable
from dataclasses import dataclass
from typing import Any

from core.events import EventHub
from core.net.reachability import ReachabilityProber
from core.settings import CoreSettings
from protocol.models import EventType

log = logging.getLogger(__name__)

FLUSH_INTERVAL_SEC = 0.2
INITIAL_DELAY_MAX_SEC = 3.0
JITTER = 0.1


@dataclass
class _Target:
    iid: str
    host: str
    port: int
    online: bool | None = None
    checked_at: float | None = None
    due: float = 0.0
    pending: bool = False
    # Меняется при смене адреса: запоздалый результат прежнего адреса отбрасывается.
    generation: int = 0
    # Для кого проверка (подпись в мониторе ресурсов): "application", "web" или "nodes".
    source: str = "application"

    def entry(self) -> dict[str, Any]:
        return {"iid": self.iid, "online": self.online, "checked_at": self.checked_at}


class StatusService:
    def __init__(
        self, prober: ReachabilityProber, hub: EventHub, settings: CoreSettings
    ) -> None:
        self._prober = prober
        self._hub = hub
        self._settings = settings
        self._lock = threading.Lock()
        self._cond = threading.Condition(self._lock)
        self._targets: dict[str, _Target] = {}
        self._heap: list[tuple[float, int, str, int]] = []
        self._order = itertools.count()
        self._changed: dict[str, dict[str, Any]] = {}
        self._flush_at: float | None = None
        self._stopped = False
        self._thread: threading.Thread | None = None
        # Подписчики смены статуса хоста (iid, online): вызываются вне блокировки.
        self._listeners: list[Callable[[str, bool | None], None]] = []
        # Каждый результат проверки, не только смена статуса (сбор сведений при пинге).
        self._result_listeners: list[Callable[[str, bool], None]] = []

    # --- Управление ---------------------------------------------------------

    def start(self) -> None:
        with self._lock:
            if self._thread is not None:
                return
            self._thread = CtxThread(
                target=self._run, name="core-status", daemon=True
            )
            self._thread.start()

    def stop(self) -> None:
        with self._cond:
            self._stopped = True
            self._cond.notify_all()
            thread = self._thread
        if thread is not None and thread is not threading.current_thread():
            thread.join(timeout=2)

    def sync(self, hosts: list[dict[str, Any]], sources: dict[str, str] | None = None) -> None:
        """Привести набор проверок к списку хостов (вызывается при каждом изменении).

        sources - для кого проверяется хост (iid -> "application", "web" или "nodes"), по умолчанию
        для программы.
        """
        sources = sources or {}
        now = time.monotonic()
        changes: list[tuple[str, bool | None]] = []
        with self._cond:
            wanted: dict[str, tuple[str, int]] = {}
            for data in hosts:
                iid = data.get("iid")
                address = str(data.get("host") or "").strip()
                if not iid or not address:
                    continue
                port = data.get("port") or self._settings.ssh_port or 22
                wanted[iid] = (address, int(port))
            for iid in list(self._targets):
                if iid not in wanted:
                    if self._targets[iid].online is not None:
                        changes.append((iid, None))
                    del self._targets[iid]
                    self._changed.pop(iid, None)
            for iid, (address, port) in wanted.items():
                target = self._targets.get(iid)
                if target is None:
                    target = _Target(iid, address, port)
                    self._targets[iid] = target
                    self._schedule(target, now + random.uniform(0, INITIAL_DELAY_MAX_SEC))
                elif (target.host, target.port) != (address, port):
                    target.host, target.port = address, port
                    target.generation += 1
                    target.pending = False
                    if target.online is not None:
                        target.online = None
                        target.checked_at = None
                        self._mark_changed(target, now)
                        changes.append((iid, None))
                    self._schedule(target, now)
                target.source = sources.get(iid, "application")
            self._cond.notify()
        self._notify(changes)

    def update_settings(self, settings: CoreSettings) -> None:
        """Новые интервал и таймаут - со следующих проверок; порт по умолчанию - при sync."""
        with self._cond:
            self._settings = settings
            self._cond.notify()

    def check_now(self, iids: list[str] | None = None) -> int:
        """Проверить сейчас; хост с проверкой в работе пропускается. Вернуть число."""
        now = time.monotonic()
        count = 0
        with self._cond:
            for iid, target in self._targets.items():
                if iids and iid not in iids:
                    continue
                if not target.pending:
                    self._schedule(target, now)
                    count += 1
            self._cond.notify()
        return count

    def add_listener(self, listener: Callable[[str, bool | None], None]) -> None:
        self._listeners.append(listener)

    def remove_listener(self, listener: Callable[[str, bool | None], None]) -> None:
        """Снять подписчика (веб-сервер при остановке: его приложение создаётся заново)."""
        try:
            self._listeners.remove(listener)
        except ValueError:
            pass

    def add_result_listener(self, listener: Callable[[str, bool], None]) -> None:
        """Вызывается в потоке пробера после каждой проверки: только короткая работа."""
        self._result_listeners.append(listener)

    def online(self, iid: str) -> bool | None:
        """Последний статус хоста; None - не проверялся или не проверяется."""
        with self._lock:
            target = self._targets.get(iid)
            return target.online if target is not None else None

    def _notify(self, changes: list[tuple[str, bool | None]]) -> None:
        listeners = list(self._listeners)
        for iid, online in changes:
            for listener in listeners:
                try:
                    listener(iid, online)
                except Exception:  # noqa: BLE001 - подписчик не останавливает проверки
                    log.exception("StatusService: сбой подписчика")

    def snapshot(self) -> list[dict[str, Any]]:
        with self._lock:
            return [t.entry() for t in self._targets.values()]

    # --- Планировщик ----------------------------------------------------------

    def _schedule(self, target: _Target, due: float) -> None:
        """Назначить срок; прежняя запись кучи станет устаревшей по полю due."""
        target.due = due
        heapq.heappush(self._heap, (due, next(self._order), target.iid, target.generation))

    def _mark_changed(self, target: _Target, now: float) -> None:
        self._changed[target.iid] = target.entry()
        if self._flush_at is None:
            self._flush_at = now + FLUSH_INTERVAL_SEC

    def _interval(self) -> float:
        base = float(self._settings.ping_interval)
        return base * random.uniform(1 - JITTER, 1 + JITTER)

    def _run(self) -> None:
        try:
            while True:
                to_probe: list[tuple[str, str, int, int, bool, str]] = []
                batch: list[dict[str, Any]] = []
                with self._cond:
                    if self._stopped:
                        return
                    now = time.monotonic()
                    while self._heap and self._heap[0][0] <= now:
                        due, _order, iid, generation = heapq.heappop(self._heap)
                        target = self._targets.get(iid)
                        if (
                            target is None
                            or target.generation != generation
                            or target.due != due
                            or target.pending
                        ):
                            continue
                        target.pending = True
                        to_probe.append(
                            (iid, target.host, target.port, generation, target.online is True, target.source)
                        )
                    if self._flush_at is not None and now >= self._flush_at:
                        batch = list(self._changed.values())
                        self._changed.clear()
                        self._flush_at = None
                    if not to_probe and not batch:
                        timeout = 1.0
                        if self._heap:
                            timeout = min(timeout, self._heap[0][0] - now)
                        if self._flush_at is not None:
                            timeout = min(timeout, self._flush_at - now)
                        self._cond.wait(max(0.0, timeout))
                        continue
                if batch:
                    self._hub.publish(EventType.STATUS_CHANGED, {"items": batch})
                for iid, host, port, generation, was_online, source in to_probe:
                    self._submit(iid, host, port, generation, was_online, source)
        except Exception:  # noqa: BLE001 - без планировщика статусы бы застыли молча
            log.exception("StatusService: сбой планировщика")

    def _submit(
        self, iid: str, host: str, port: int, generation: int, was_online: bool, source: str = "application"
    ) -> None:
        future = self._prober.probe(
            host,
            port,
            self._settings.ping_timeout,
            metadata={"type": "host_ping", "host": host, "source": source},
            # Недоступные хосты держат соединение весь таймаут: отдельная очередь
            # не даёт им задерживать проверку хостов, которые были в сети.
            group="host_ping:online" if was_online else "host_ping:offline",
        )
        future.add_done_callback(
            lambda f, iid=iid, generation=generation: self._on_result(iid, generation, f)
        )

    def _on_result(self, iid: str, generation: int, future: Future[bool]) -> None:
        """Выполняется в потоке пробера: только короткая работа под блокировкой."""
        ok = False if future.cancelled() else bool(future.result())
        now = time.monotonic()
        changed = False
        with self._cond:
            target = self._targets.get(iid)
            if target is None or target.generation != generation:
                return
            target.pending = False
            target.checked_at = time.time()
            if target.online != ok:
                target.online = ok
                changed = True
                self._mark_changed(target, now)
            self._schedule(target, now + self._interval())
            self._cond.notify()
        if changed:
            self._notify([(iid, ok)])
        for listener in self._result_listeners:
            try:
                listener(iid, ok)
            except Exception:  # noqa: BLE001 - подписчик не останавливает проверки
                log.exception("StatusService: сбой подписчика результатов")
