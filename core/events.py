"""Шина событий ядра без Qt.

Сервисы публикуют события из любого потока. Хаб нумерует их (`seq` строго растёт
на 1), держит кольцевой буфер для досылки после переподключения и раздаёт копии
подписчикам. Подписчик - очередь asyncio в цикле uvicorn; передача в неё идёт через
`call_soon_threadsafe`, поэтому публикация не ждёт медленных клиентов.

Медленный подписчик не тормозит остальных: при переполнении его очереди он
получает признак `overflowed`, и соединение закрывается (клиент переподключится
с `since` и, если буфер ещё держит события, ничего не потеряет).
"""

from __future__ import annotations

import asyncio
import threading
import time
from collections import deque
from collections.abc import Callable
from typing import Any

BUFFER_SIZE = 4096
SUBSCRIBER_QUEUE_SIZE = 1024
# Служебное значение очереди: соединение нужно закрыть, клиентам не отправляется.
CLOSE_EVENT: dict[str, Any] = {"type": "__close__"}


class Subscriber:
    def __init__(self, loop: asyncio.AbstractEventLoop) -> None:
        self.loop = loop
        self.queue: asyncio.Queue[dict[str, Any]] = asyncio.Queue(
            maxsize=SUBSCRIBER_QUEUE_SIZE
        )
        self.overflowed = False

    def offer(self, event: dict[str, Any]) -> None:
        """Выполняется в цикле подписчика."""
        if self.overflowed:
            return
        try:
            self.queue.put_nowait(event)
        except asyncio.QueueFull:
            self.overflowed = True


class EventHub:
    def __init__(self) -> None:
        self._lock = threading.Lock()
        self._seq = 0
        self._buffer: deque[dict[str, Any]] = deque(maxlen=BUFFER_SIZE)
        self._subscribers: set[Subscriber] = set()
        self._last_client_change = time.monotonic()
        self._listeners: list[Callable[[int], None]] = []

    @property
    def seq(self) -> int:
        with self._lock:
            return self._seq

    def publish(self, event_type: str, data: dict[str, Any] | None = None) -> int:
        """Опубликовать событие; вернуть его номер. Безопасно из любого потока."""
        with self._lock:
            self._seq += 1
            event = {
                "seq": self._seq,
                "type": event_type,
                "ts": time.time(),
                "data": data or {},
            }
            self._buffer.append(event)
            # Постановка в очередь подписчика - под той же блокировкой, что и номер: иначе
            # два потока могли бы поставить события не по порядку номеров, а клиент
            # отбрасывает событие с номером меньше уже полученного как повтор.
            for sub in self._subscribers:
                try:
                    sub.loop.call_soon_threadsafe(sub.offer, event)
                except RuntimeError:
                    pass  # Цикл подписчика уже закрыт, отписка придёт следом.
        return event["seq"]

    def publish_volatile(self, event_type: str, data: dict[str, Any] | None = None) -> None:
        """Событие без номера и без досылки: только текущим подписчикам.

        Для частого живого вывода команд: он не должен вытеснять из буфера события,
        нужные для досылки, а пропущенное восстанавливается запросом состояния.
        Порядок относительно `publish` из того же потока сохраняется.
        """
        event = {"type": event_type, "ts": time.time(), "data": data or {}}
        with self._lock:
            for sub in self._subscribers:
                try:
                    sub.loop.call_soon_threadsafe(sub.offer, event)
                except RuntimeError:
                    pass

    def subscribe(
        self, loop: asyncio.AbstractEventLoop, since: int | None
    ) -> tuple[Subscriber, list[dict[str, Any]] | None, int]:
        """Подписаться атомарно с выборкой пропущенного.

        Возвращает подписчика, список событий после `since` (None - нужна полная
        пересинхронизация) и текущий `seq`.
        """
        sub = Subscriber(loop)
        with self._lock:
            backlog: list[dict[str, Any]] | None = []
            if since is not None:
                if since > self._seq:
                    # Номер из другого запуска ядра: досылать нечего, нужен resync.
                    backlog = None
                elif since < self._seq:
                    oldest = self._buffer[0]["seq"] if self._buffer else self._seq + 1
                    if since + 1 < oldest:
                        backlog = None
                    else:
                        backlog = [e for e in self._buffer if e["seq"] > since]
            self._subscribers.add(sub)
            self._last_client_change = time.monotonic()
            seq = self._seq
            count = len(self._subscribers)
            listeners = list(self._listeners)
        for listener in listeners:
            listener(count)
        return sub, backlog, seq

    def close_all(self) -> None:
        """Попросить всех подписчиков закрыть соединения (завершение ядра)."""
        with self._lock:
            targets = list(self._subscribers)
        for sub in targets:
            try:
                sub.loop.call_soon_threadsafe(sub.offer, CLOSE_EVENT)
            except RuntimeError:
                pass

    def unsubscribe(self, sub: Subscriber) -> None:
        with self._lock:
            self._subscribers.discard(sub)
            self._last_client_change = time.monotonic()
            count = len(self._subscribers)
            listeners = list(self._listeners)
        for listener in listeners:
            listener(count)

    def client_count(self) -> int:
        with self._lock:
            return len(self._subscribers)

    def idle_seconds(self) -> float | None:
        """Сколько секунд нет ни одного подписчика; None, если подписчики есть."""
        with self._lock:
            if self._subscribers:
                return None
            return time.monotonic() - self._last_client_change

    def add_client_listener(self, listener: Callable[[int], None]) -> None:
        """Уведомлять об изменении числа подписчиков (вызов вне блокировки)."""
        with self._lock:
            self._listeners.append(listener)
