"""Запуски диагностики для окон: результаты порциями, ход, журнал, отмена.

События (у всех `client_id` и `run_id`):
- `diagnostics.results` {results: [{iid, key, state, state_text, icon, text, detail, duration, timestamp}]}
  - порции не чаще раза в 50 мс;
- `diagnostics.progress` {completed, active, waiting};
- `diagnostics.message` {host, component, message} - строка журнала;
- `diagnostics.error` {message} - ошибка запуска;
- `diagnostics.finished` {failed} - после drain задач и последней порции результатов.

Запуски клиента отменяются вместе с его потоком событий.
"""

from __future__ import annotations

import threading
from core.context import CtxThread
import time
from typing import Any, Callable

from core.errors import Invalid, NotFound
from core.storage.secret_fields import reveal_vnc_password
from core.hosts.diagnostics.runner import DiagnosticsDevice, DiagnosticsRunner, RunnerSettings
from core.hosts.diagnostics.state import CheckResult

FLUSH_INTERVAL = 0.05


class _Run:
    def __init__(self, client_id: str, runner: DiagnosticsRunner) -> None:
        self.client_id = client_id
        self.runner = runner
        self.lock = threading.Lock()
        self.pending: list[dict[str, Any]] = []
        self.thread: threading.Thread | None = None


class DiagnosticsService:
    def __init__(self, publish: Callable[[str, dict], Any], hosts: Callable[[str], dict],
                 settings: Callable[[], dict[str, Any]], veyon_key: Callable[[], str | None]) -> None:
        self._publish = publish
        self._hosts = hosts
        self._settings = settings
        self._veyon_key = veyon_key
        self._lock = threading.Lock()
        self._runs: dict[str, _Run] = {}

    def start(self, client_id: str, iids: list[str], components: list[str], run_id: str = "") -> dict[str, Any]:
        """Запустить проверку; номер запуска может задать окно (события до ответа не теряются)."""
        if run_id and (len(run_id) > 64 or not all(ch.isalnum() or ch == "-" for ch in run_id)):
            raise Invalid("Неверный номер запуска")
        with self._lock:
            if run_id in self._runs:
                raise Invalid("Запуск с таким номером уже идёт")
        components = [c for c in components if c in ("ssh", "veyon", "vnc")]
        if not components:
            raise Invalid("Не выбраны компоненты проверки")
        devices = []
        for iid in iids:
            try:
                devices.append(DiagnosticsDevice.from_host(self._hosts(iid)))
            except Exception:  # noqa: BLE001 - хоста нет в списке
                raise NotFound(f"Хост не найден: {iid}") from None
        if not devices:
            raise Invalid("Не выбраны хосты")
        holder: dict[str, _Run] = {}

        def event(kind: str, data: dict[str, Any]) -> None:
            run = holder["run"]
            self._publish(kind, {"client_id": run.client_id, "run_id": run.runner.run_id, **data})

        def on_result(result: CheckResult) -> None:
            run = holder["run"]
            item = {
                "iid": result.device.iid or result.device.host,
                "key": result.key,
                "state": result.state.name.lower(),
                "state_text": result.state.value,
                "icon": result.icon,
                "text": result.text,
                "detail": result.detail,
                "duration": round(result.duration, 3),
                "timestamp": result.timestamp,
            }
            with run.lock:
                run.pending.append(item)

        last_progress: list[tuple[int, int, int]] = []

        def on_progress(completed: int, active: int, waiting: int) -> None:
            # Ход публикуется только при изменении (цикл запуска проверяет его каждые 100 мс).
            if last_progress and last_progress[0] == (completed, active, waiting):
                return
            last_progress[:] = [(completed, active, waiting)]
            event("diagnostics.progress", {"completed": completed, "active": active, "waiting": waiting})

        def flush(run: _Run) -> None:
            # Порция публикуется под той же блокировкой: итог запуска не обгонит последние результаты.
            with run.lock:
                batch, run.pending = run.pending, []
                if batch:
                    event("diagnostics.results", {"results": batch})

        def on_finished() -> None:
            run = holder["run"]
            flush(run)
            event("diagnostics.finished", {"failed": run.runner.failed})

        runner = DiagnosticsRunner(
            devices, components, self._runner_settings(), self._veyon_key, on_result,
            lambda host, component, message: event("diagnostics.message",
                                                   {"host": host, "component": component, "message": message}),
            lambda message: event("diagnostics.error", {"message": message}),
            on_progress,
            on_finished,
            run_id,
        )
        run = _Run(client_id, runner)
        holder["run"] = run

        def work() -> None:
            stop = threading.Event()

            def flusher() -> None:
                while not stop.wait(FLUSH_INTERVAL):
                    flush(run)

            flushing = CtxThread(target=flusher, name="diagnostics-flush", daemon=True)
            flushing.start()
            try:
                runner.run()
            finally:
                stop.set()
                flushing.join(1)
                with self._lock:
                    self._runs.pop(runner.run_id, None)

        with self._lock:
            self._runs[runner.run_id] = run
        run.thread = CtxThread(target=work, name="diagnostics", daemon=True)
        run.thread.start()
        return {"run_id": runner.run_id}

    def _runner_settings(self) -> RunnerSettings:
        settings = self._settings()

        def number(section: str, key: str, default: int, low: int, high: int) -> int:
            value = (settings.get(section) or {}).get(key, default)
            return value if type(value) is int and low <= value <= high else default

        return RunnerSettings(
            vnc_password=reveal_vnc_password(settings),
            veyon_server_port=number("veyon", "server_port", 11100, 1, 65535),
            vnc_port=number("vnc", "port", 5900, 1, 65535),
            ssh_port=number("ssh", "port", 22, 1, 65535),
            connect_timeout=number("ssh", "connect_timeout", 5, 1, 600),
            auth_timeout=number("ssh", "ssh_connect_timeout", 10, 1, 600),
            window=number("network", "thread_count", 8, 1, 1024),
        )

    def cancel(self, run_id: str, client_id: str | None = None) -> bool:
        with self._lock:
            run = self._runs.get(run_id)
        if run is None or (client_id and run.client_id != client_id):
            return False
        run.runner.abort()
        return True

    def cancel_client(self, client_id: str) -> None:
        with self._lock:
            runs = [run for run in self._runs.values() if run.client_id == client_id]
        for run in runs:
            run.runner.abort()

    def stop(self, timeout: float = 10.0) -> None:
        with self._lock:
            runs = list(self._runs.values())
        for run in runs:
            run.runner.abort()
        deadline = time.monotonic() + timeout
        for run in runs:
            if run.thread is not None:
                run.thread.join(max(0.0, deadline - time.monotonic()))
