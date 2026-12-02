"""Локальные команды службы выполняет клиент, а не ядро.

Ядро-служба работает от SYSTEM/root без рабочего стола пользователя: локальная команда
задачи, запущенная ей, шла бы не от того пользователя и не в его сеансе. Поэтому в режиме
службы исполнитель локальных команд передаёт команду клиенту, запустившему задание:
событие `local.run {run_id, client_id, command, timeout, host}`, вывод частями -
`POST /local-runs/{run_id}/output`, итог - `POST /local-runs/{run_id}/finish`,
отмена - событие `local.cancel {run_id}`. Задание из веба или ноды (клиента нет) получает
понятную ошибку.

Ядро пользователя работает от имени того же пользователя, что и клиент: там команда
выполняется в ядре, как раньше.
"""

from __future__ import annotations

import threading
import time
import uuid
from collections.abc import Callable
from dataclasses import dataclass, field
from typing import Any

from core.errors import NotFound

NO_CLIENT = "Локальные команды выполняются только из программы (служба работает без рабочего стола пользователя)"


@dataclass
class _Run:
    client_id: str
    progress: Callable[[str], None]
    done: threading.Event = field(default_factory=threading.Event)
    chunks: list[str] = field(default_factory=list)
    success: bool = False
    error: str = ""


class LocalRunHub:
    def __init__(self, publish: Callable[[str, dict], Any], client_of_job: Callable[[], str]) -> None:
        self._publish = publish
        self._client_of_job = client_of_job
        self._lock = threading.Lock()
        self._runs: dict[str, _Run] = {}

    def run(self, host: str, command: str, timeout: int, aborting: Callable[[], bool],
            progress: Callable[[str], None]) -> tuple[str, bool]:
        """Выполнить команду у клиента задания; вернуть (вывод, успех)."""
        client_id = self._client_of_job()
        if not client_id:
            return NO_CLIENT, False
        run_id = uuid.uuid4().hex
        run = _Run(client_id, progress)
        with self._lock:
            self._runs[run_id] = run
        self._publish("local.run", {"run_id": run_id, "client_id": client_id, "command": command,
                                    "timeout": int(timeout or 0), "host": host})
        started = time.monotonic()
        # Запас на запуск процесса у клиента и доставку итога.
        limit = (timeout + 15) if timeout else None
        try:
            while not run.done.wait(0.1):
                if aborting():
                    self._publish("local.cancel", {"run_id": run_id, "client_id": client_id})
                    return "".join(run.chunks) + "\nПрервано пользователем\n", False
                if limit is not None and time.monotonic() - started > limit:
                    self._publish("local.cancel", {"run_id": run_id, "client_id": client_id})
                    return "".join(run.chunks) + f"\nЛокальная команда превысила время ожидания {timeout} секунд\n", False
            text = "".join(run.chunks)
            if run.error:
                text += run.error
            return text, run.success
        finally:
            with self._lock:
                self._runs.pop(run_id, None)

    def output(self, run_id: str, text: str) -> None:
        with self._lock:
            run = self._runs.get(run_id)
        if run is None:
            raise NotFound("Локальная команда не найдена")
        run.chunks.append(text)
        run.progress(text)

    def finish(self, run_id: str, success: bool, error: str = "") -> None:
        with self._lock:
            run = self._runs.get(run_id)
        if run is None:
            raise NotFound("Локальная команда не найдена")
        run.success = success
        run.error = error
        run.done.set()

    def client_gone(self, client_id: str) -> None:
        """Поток событий клиента закрыт: его команды завершаются ошибкой."""
        with self._lock:
            runs = [run for run in self._runs.values() if run.client_id == client_id]
        for run in runs:
            run.error = "\nКлиент отключился до завершения команды\n"
            run.done.set()


class _DelegateSlot:
    """Хаб локальных команд одного runtime."""

    def __init__(self) -> None:
        self.hub: LocalRunHub | None = None


def _slot() -> _DelegateSlot:
    from core import context

    return context.current().state("local_delegate", _DelegateSlot)


def set_delegate(hub: LocalRunHub | None) -> None:
    _slot().hub = hub


def delegate() -> LocalRunHub | None:
    return _slot().hub
