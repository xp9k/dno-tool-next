"""Координатор сеанса удалённой записи и рабочих потоков окна.

Операции хоста (запуск, опрос, остановка) идут по одной; пока сеанс активен,
состояние опрашивается каждые 2 с. Итог потока применяется только после его
завершения. Закрытие окна с остановкой сначала дожидается результата запуска,
затем останавливает тот же процесс; неизвестный итог остановки приостанавливает
закрытие, чтобы можно было повторить. Отсоединение (`detach`) оставляет процесс
работать на хосте; `attach` подключается к найденной там сессии.
"""

from __future__ import annotations

import threading
from core.context import CtxThread, CtxTimer
from enum import Enum
from typing import Any, Callable

from core.commands.device import Device
from core.hosts.recording.session import RecordingSession, SessionOperation

POLL_INTERVAL = 2.0


class RecordingState(str, Enum):
    PREPARING = "Подготовка"
    STARTING = "Запуск"
    RUNNING = "Работа"
    RESTARTING = "Перезапуск процесса"
    STOPPING = "Остановка"
    COMPLETED = "Завершено"
    ERROR = "Ошибка"
    LOST = "Связь потеряна / остановка не подтверждена"


class RecordingCoordinator:
    """Состояние сеанса; колбэки вызываются под общей блокировкой координатора.

    `changed()` - состояние изменилось, `snapshot(dict)` - ответ супервизора,
    `log(str)` - строка журнала, `drained()` - закрытие завершено.
    """

    def __init__(self, changed: Callable[[], None], snapshot: Callable[[dict], None],
                 log: Callable[[str], None], drained: Callable[[], None]) -> None:
        self.lock = threading.RLock()
        self._changed = changed
        self._snapshot = snapshot
        self._log = log
        self._drained = drained
        self.session: RecordingSession | None = None
        self.state = RecordingState.COMPLETED
        self.workers: set[Any] = set()
        self.threads: set[threading.Thread] = set()
        self.operation: SessionOperation | None = None
        self.closing = False
        self.stop_requested = False
        self.stopping = False
        self.downloadable = False
        self._timer: threading.Timer | None = None
        self._last_log: list[str] = []
        self._drain_emitted = False
        # Последний ответ супервизора: зрители и перезапуски трансляции.
        self.viewers: int | None = None
        self.restarts = 0

    @property
    def active(self) -> bool:
        return self.session is not None and self.state not in (RecordingState.COMPLETED, RecordingState.ERROR)

    @property
    def stop_unconfirmed(self) -> bool:
        """Остановка уже запрашивалась, но её результат неизвестен."""
        return (self.session is not None and self.stopping and self.operation is None
                and self.state == RecordingState.LOST)

    # --- Потоки ---------------------------------------------------------------
    def own(self, worker: Any, callback: Callable[[], None], name: str = "recording") -> None:
        """Запустить `worker.run()` в потоке; `callback` - после завершения, под блокировкой."""

        def run() -> None:
            try:
                worker.run()
            finally:
                with self.lock:
                    self.workers.discard(worker)
                    self.threads.discard(threading.current_thread())
                    callback()
                    self._changed()
                    self._check_drained()

        thread = CtxThread(target=run, name=name, daemon=True)
        with self.lock:
            self.workers.add(worker)
            self.threads.add(thread)
        thread.start()

    def _arm_timer(self) -> None:
        self._stop_timer()
        timer = CtxTimer(POLL_INTERVAL, self.poll)
        timer.daemon = True
        self._timer = timer
        timer.start()

    def _stop_timer(self) -> None:
        if self._timer is not None:
            self._timer.cancel()
            self._timer = None

    # --- Сеанс ----------------------------------------------------------------
    def start(self, device: Device, settings: dict, mode: str, output: str = "", protect: bool = False) -> bool:
        with self.lock:
            if self.active or self.operation or self.closing:
                return False
            self.state = RecordingState.PREPARING
            self.downloadable = False
            self.session = RecordingSession.create(device, settings, mode, output, protect)
            self.stop_requested = False
            self.stopping = False
            self._last_log = []
            self.viewers, self.restarts = None, 0
            self._changed()
            self._operate("start")
            return True

    def attach(self, session: RecordingSession) -> bool:
        """Подключиться к сессии, запущенной раньше (окно закрывали)."""
        with self.lock:
            if self.active or self.operation or self.closing:
                return False
            self.session = session
            self.state = RecordingState.STARTING
            self.downloadable = False
            self.stop_requested = False
            self.stopping = False
            self._last_log = []
            self.viewers, self.restarts = None, 0
            self._changed()
            self._operate("status")
            return True

    def detach(self) -> None:
        """Закрыть окно, оставив сессию работать на хосте.

        Операции SSH отменяются: запуск, прерванный на середине, найдёт `list`
        при следующем открытии окна, а сама сессия от SSH не зависит.
        """
        with self.lock:
            self.closing = True
            self._stop_timer()
            if self.session is not None and self.active:
                self._log("[INFO] Окно закрыто, сессия продолжает работу на хосте")
            self.session = None
            self.state = RecordingState.COMPLETED
            self.operation = None
            for worker in list(self.workers):
                worker.cancel()
            self._changed()
            self._check_drained()

    def _operate(self, action: str) -> None:
        if self.operation is not None or self.session is None:
            return
        worker = SessionOperation(self.session, action)
        self.operation = worker
        if action == "start":
            self.state = RecordingState.STARTING
        elif action == "stop":
            self.state = RecordingState.STOPPING
        self._changed()

        def apply() -> None:
            if worker.session is not self.session or self.operation is not worker:
                return
            self.operation = None
            if worker.error:
                self.state = (RecordingState.ERROR if action == "start" and not worker.dispatched
                              else RecordingState.LOST)
                self._log("[ERROR] " + worker.error)
            else:
                self._apply_result(worker.result)
            if self.active and self.stop_requested:
                self.stop_requested = False
                if action != "stop":
                    self._operate("stop")
            if self.active and not self.closing:
                self._arm_timer()
            else:
                self._stop_timer()
            # При неизвестном итоге закрытие приостанавливается, доступен повтор.
            if self.closing and self.state == RecordingState.LOST:
                self.closing = False

        self.own(worker, apply, "recording-" + action)

    def _apply_result(self, result: dict) -> None:
        self._snapshot(result)
        state = result.get("state")
        self.state = {
            "starting": RecordingState.STARTING,
            "running": RecordingState.RUNNING,
            "restarting": RecordingState.RESTARTING,
            "completed": RecordingState.COMPLETED,
            "error": RecordingState.ERROR,
        }.get(state, RecordingState.LOST)
        if self.stopping and state in ("running", "starting", "restarting"):
            self.state = RecordingState.LOST
        viewers = result.get("viewers")
        self.viewers = viewers if isinstance(viewers, int) else None
        self.restarts = int(result.get("restarts") or 0)
        # Прерванная извне запись (перезагрузка хоста) тоже скачивается: mkv и ts
        # читаются и без финализации.
        self.downloadable = self.session.mode == "record" and (
            state == "completed" or (bool(result.get("interrupted")) and int(result.get("size") or 0) > 0))
        if result.get("error"):
            self._log("[ERROR] " + result["error"])
        if result.get("warning"):
            self._log("[WARN] " + result["warning"])
        if result.get("launcher"):
            launchers = {
                "systemd": "системная служба systemd",
                "systemd-sudo": "системная служба systemd через sudo",
                "systemd-user": "служба пользователя systemd",
                "setsid": "отдельный процесс (setsid)",
            }
            self._log("[INFO] Способ запуска на хосте: " + launchers.get(result["launcher"], str(result["launcher"])))
        lines = result.get("log", [])
        if lines != self._last_log:
            # Хвосты журнала перекрываются: повторённые строки историю не раздувают.
            overlap = 0
            for length in range(min(len(lines), len(self._last_log)), 0, -1):
                if self._last_log[-length:] == lines[:length]:
                    overlap = length
                    break
            for line in lines[overlap:]:
                self._log("[REMOTE] " + line)
            self._last_log = lines

    def poll(self) -> None:
        with self.lock:
            if self.active and not self.operation:
                self._operate("status")

    def stop(self) -> None:
        with self.lock:
            self._stop_timer()
            self.stopping = True
            if not self.active:
                self._check_drained()
                return
            if self.operation:
                self.stop_requested = True
                self.state = RecordingState.STOPPING
                self._changed()
            else:
                self._operate("stop")

    def abandon(self) -> None:
        """Отказаться от сеанса без подтверждения: процесс на хосте мог остаться."""
        with self.lock:
            if self.operation is not None:
                return
            self._log("[WARN] Сессия оставлена без подтверждения остановки; "
                      "процесс на удалённом хосте может продолжать работу")
            self.session = None
            self.state = RecordingState.COMPLETED
            self.closing = True
            self._changed()
            # Остальные потоки (загрузка) отменяются тем же путём, что и при закрытии.
            self.shutdown()

    def shutdown(self) -> None:
        with self.lock:
            self.closing = True
            self._stop_timer()
            for worker in list(self.workers):
                if worker is self.operation:
                    # Сначала итог запуска, затем остановка того же процесса.
                    continue
                worker.cancel()
            self.stop()
            self._check_drained()

    def _check_drained(self) -> None:
        if self.closing and not self.workers and not self.active and not self._drain_emitted:
            self._drain_emitted = True
            self._drained()

    @property
    def drained(self) -> bool:
        return self._drain_emitted

    def join(self, timeout: float) -> None:
        """Дождаться рабочих потоков (завершение ядра)."""
        import time

        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            with self.lock:
                threads = list(self.threads)
            if not threads:
                return
            for thread in threads:
                thread.join(max(0.0, min(0.2, deadline - time.monotonic())))
