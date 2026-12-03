"""Запись трансляции хоста на этот компьютер: ядро принимает поток (RTSP, TCP, HTTP) и пишет MKV.

Записью владеет ядро: закрытие окна её не останавливает, остановка - действием окна или маршрутом,
остановкой трансляции этим окном или завершением ядра. Короткий обрыв (перезапуск процесса на
хосте) запись переживает в том же файле; после долгого поток открывается снова уже в новый файл,
пока данных нет дольше `GIVE_UP_SECONDS`. Файлы создаются от имени пользователя, запустившего
запись. Событие `recording.local` {items} - всем программам: при смене состояния и раз в секунду,
пока идёт запись.
"""

from __future__ import annotations

import logging
import re
import threading
import time
from dataclasses import dataclass, field
from datetime import datetime
from pathlib import Path
from typing import Any, Callable
from urllib.parse import urlsplit

from core.cameras.recording import RecordWorker
from core.context import CtxThread
from core.errors import Busy, Invalid
from core.session_user import SessionUser

log = logging.getLogger(__name__)

EVENT = "recording.local"
# Тайм-аут открытия и чтения потока, секунды.
STREAM_TIMEOUT = 10.0
# Обрыв короче этого продолжает тот же файл.
RECONNECT_GRACE = 15.0
# Паузы между повторными подключениями после обрыва.
RETRY_DELAYS = (2.0, 4.0, 8.0, 15.0)
# Без данных дольше этого запись прекращается с ошибкой.
GIVE_UP_SECONDS = 120.0
ACTIVE = ("starting", "recording", "reconnecting")
_UNSAFE = re.compile(r'[\\/:*?"<>|\s]+')


class StreamRecordWorker(RecordWorker):
    """Поток записи трансляции: тот же сеанс PyAV, что у камер, источник - поток хоста."""

    log_label = "Запись потока хоста"

    def _capture(self, service: Any, output: Any, context: Any) -> None:
        from core.media.types import RecordOptions

        service.record_stream(self._source, output, context, STREAM_TIMEOUT,
                              RecordOptions(reconnect_grace=RECONNECT_GRACE))


@dataclass
class LocalRecording:
    iid: str
    name: str
    url: str
    directory: str
    owner: SessionUser | None = None
    worker: StreamRecordWorker | None = None
    status: str = "starting"
    path: str = ""
    size: int = 0
    started: float = 0.0
    error: str = ""
    failures: int = 0
    retry_at: float = 0.0
    last_data: float = 0.0
    stopping: bool = False
    files: list[str] = field(default_factory=list)

    @property
    def active(self) -> bool:
        return self.status in ACTIVE

    def public(self) -> dict[str, Any]:
        # Адрес потока (в нём может быть пароль RTSP) наружу не отдаётся.
        return {"iid": self.iid, "name": self.name, "status": self.status, "active": self.active,
                "directory": self.directory, "path": self.path, "size": self.size, "started": self.started,
                "elapsed": max(0.0, time.time() - self.started) if self.started and self.active else 0.0,
                "error": self.error, "files": list(self.files)}


def output_name(name: str, when: datetime | None = None) -> str:
    """Имя файла записи: имя хоста и время начала."""
    stem = _UNSAFE.sub("_", name).strip("._") or "host"
    return f"{stem}_{(when or datetime.now()).strftime('%Y-%m-%d_%H-%M-%S')}.mkv"


class LocalStreamRecorder:
    def __init__(self, publish: Callable[[str, dict], Any]) -> None:
        self._publish = publish
        self._lock = threading.Lock()
        self._items: dict[str, LocalRecording] = {}
        self._wake = threading.Event()
        self._closed = False
        self._ticker: CtxThread | None = None

    # --- Состояние ----------------------------------------------------------------
    def state(self) -> list[dict[str, Any]]:
        with self._lock:
            return [item.public() for item in self._items.values()]

    def has_active(self) -> bool:
        with self._lock:
            return any(item.active for item in self._items.values())

    def _changed(self) -> None:
        self._publish(EVENT, {"items": self.state()})

    # --- Управление ---------------------------------------------------------------
    def start(self, iid: str, name: str, url: str, directory: str, owner: SessionUser | None = None) -> dict:
        if not url:
            raise Invalid("Адрес потока неизвестен")
        directory = str(directory or "").strip()
        if not directory or not Path(directory).is_absolute():
            raise Invalid("Укажите полный путь к папке записи")
        with self._lock:
            if self._closed:
                raise Busy("Ядро завершается")
            current = self._items.get(iid)
            if current is not None and (current.active or current.worker is not None):
                raise Busy("Запись потока этого хоста уже идёт")
            item = LocalRecording(iid, name or iid, url, directory, owner, started=time.time(),
                                  last_data=time.monotonic())
            self._items[iid] = item
            self._launch(item)
            self._ensure_ticker()
            reply = item.public()
        self._changed()
        return reply

    def stop(self, iid: str) -> bool:
        with self._lock:
            item = self._items.get(iid)
            if item is None:
                return False
            item.stopping = True
            if item.worker is not None:
                item.status = "stopping"
                item.worker.stop()
            else:
                self._items.pop(iid, None)
        self._changed()
        return True

    def shutdown(self, timeout: float = 10.0) -> None:
        with self._lock:
            self._closed = True
            workers = []
            for item in self._items.values():
                item.stopping = True
                if item.worker is not None:
                    item.worker.stop()
                    workers.append(item.worker)
        self._wake.set()
        deadline = time.monotonic() + timeout
        for worker in workers:
            worker.thread.join(max(0.0, deadline - time.monotonic()))
        ticker = self._ticker
        if ticker is not None:
            ticker.join(max(0.0, deadline - time.monotonic()))

    # --- Потоки -------------------------------------------------------------------
    def _launch(self, item: LocalRecording) -> None:
        """Под блокировкой: новый поток записи в новый файл."""
        password = urlsplit(item.url).password or ""
        worker = StreamRecordWorker(item.iid, item.url, str(Path(item.directory) / output_name(item.name)), None,
                                    (password,) if password else (), self._started, self._progress,
                                    self._finished, item.owner, thread_name="stream-record")
        item.worker = worker
        item.status = "reconnecting" if item.failures or item.files else "starting"
        item.retry_at = 0.0
        worker.start()

    def _item_of(self, worker: RecordWorker) -> LocalRecording | None:
        item = self._items.get(worker.camera_id)
        return item if item is not None and item.worker is worker else None

    def _started(self, worker: RecordWorker) -> None:
        with self._lock:
            item = self._item_of(worker)
            if item is not None:
                item.path, item.size = worker.output_file, 0
        self._changed()

    def _progress(self, worker: RecordWorker, size: int) -> None:
        with self._lock:
            item = self._item_of(worker)
            if item is None:
                return
            changed = item.status != "recording"
            item.status, item.size, item.error = "recording", size, ""
            item.failures, item.last_data = 0, time.monotonic()
        if changed:
            self._changed()

    def _finished(self, worker: RecordWorker) -> None:
        with self._lock:
            item = self._item_of(worker)
            if item is None:
                return
            item.worker = None
            path = Path(worker.output_file)
            if item.path and path.is_file():
                if str(path) not in item.files:
                    item.files.append(str(path))
            elif item.path == str(path):
                # Пустую запись поток убрал сам: показывается последний настоящий файл.
                item.path = item.files[-1] if item.files else ""
            if item.stopping or self._closed:
                self._items.pop(item.iid, None)
            elif worker.permanent:
                item.status, item.error = "error", worker.reason
            elif time.monotonic() - item.last_data > GIVE_UP_SECONDS:
                item.status = "error"
                item.error = "Поток недоступен" + (f": {worker.reason}" if worker.reason else "")
            else:
                item.status, item.error = "reconnecting", worker.reason
                item.retry_at = time.monotonic() + RETRY_DELAYS[min(item.failures, len(RETRY_DELAYS) - 1)]
                item.failures += 1
                self._wake.set()
        self._changed()

    def _ensure_ticker(self) -> None:
        if self._ticker is None or not self._ticker.is_alive():
            self._ticker = CtxThread(target=self._tick_loop, name="stream-record-tick", daemon=True)
            self._ticker.start()

    def _tick_loop(self) -> None:
        """Повторные подключения и ход записи раз в секунду; поток живёт, пока есть записи."""
        while True:
            self._wake.wait(1.0)
            self._wake.clear()
            now = time.monotonic()
            with self._lock:
                if self._closed or not any(item.active for item in self._items.values()):
                    self._ticker = None
                    return
                for item in self._items.values():
                    if item.status == "reconnecting" and item.worker is None and item.retry_at <= now:
                        self._launch(item)
                recording = any(item.status == "recording" for item in self._items.values())
            if recording:
                self._changed()
