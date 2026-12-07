"""Раздача потока одного источника нескольким целям через ядро.

Один поток ведёт все каналы: источник читается, только пока у самой медленной цели в очереди
меньше HIGH байт (куски общие, память не растёт с числом целей), отправка неблокирующая.
Цель, которая не принимает данные STALL секунд, выбывает, остальные продолжают.
"""

from __future__ import annotations

import threading
import time
from dataclasses import dataclass, field
from typing import Callable

from core.hosts.clone.remote import Aborted, RemoteError, ScriptChannel

HIGH = 8 * 1024 * 1024
READ = 256 * 1024
STALL = 120.0
IDLE = 180.0
READY_TIMEOUT = 90.0


@dataclass
class RelayResult:
    replies: dict[str, dict] = field(default_factory=dict)
    errors: dict[str, str] = field(default_factory=dict)
    source_error: str = ""
    warnings: list[str] = field(default_factory=list)


def _wait_ready(channels: dict[str, ScriptChannel], abort: threading.Event, result: RelayResult,
                deadline: float) -> None:
    """Дождаться метки готовности (после sudo); не дождавшиеся выбывают."""
    waiting = dict(channels)
    while waiting:
        if abort.is_set():
            raise Aborted()
        moved = False
        for key, channel in list(waiting.items()):
            try:
                moved |= channel.poll()
            except RemoteError as error:
                result.errors[key] = str(error)
                channel.close()
                waiting.pop(key)
                continue
            if channel.ready:
                waiting.pop(key)
            elif channel.exited():
                result.errors[key] = channel.error_text() or "Команда завершилась до начала приёма"
                waiting.pop(key)
        if time.monotonic() > deadline:
            for key, channel in waiting.items():
                result.errors[key] = "Хост не ответил вовремя"
                channel.close()
            return
        if not moved:
            time.sleep(0.005)


def relay(source: ScriptChannel, targets: dict[str, ScriptChannel], abort: threading.Event,
          on_progress: Callable[[int, int], None] | None = None,
          on_drop: Callable[[str, str], None] | None = None,
          stall: float = STALL, idle: float = IDLE) -> RelayResult:
    """Поток источника (stdout send) -> stdin receive каждой цели; ответы приёма по ключам."""
    result = RelayResult()
    try:
        for key, channel in targets.items():
            try:
                channel.start()
            except RemoteError as error:
                result.errors[key] = str(error)
        _wait_ready({k: c for k, c in targets.items() if k not in result.errors}, abort, result,
                    time.monotonic() + READY_TIMEOUT)
        active = {k: c for k, c in targets.items() if k not in result.errors}
        if not active:
            return result
        source.start()
        failed: dict[str, str] = {}
        _wait_ready({"source": source}, abort, RelayResult(errors=failed), time.monotonic() + READY_TIMEOUT)
        if failed:
            result.source_error = failed["source"]
            for key in active:
                result.errors[key] = "Источник: " + result.source_error
            return result
        last_move = time.monotonic()
        last_progress = None
        source_eof = False
        source_done = False

        def drop(key: str, reason: str) -> None:
            channel = active.pop(key, None)
            if channel is None:
                return
            result.errors[key] = reason
            channel.close()
            if on_drop is not None:
                on_drop(key, reason)

        while True:
            if abort.is_set():
                raise Aborted()
            moved = source.poll()
            if source.progress != last_progress and source.progress is not None:
                last_progress = source.progress
                if on_progress is not None:
                    on_progress(*source.progress)
            for key, channel in list(active.items()):
                try:
                    moved |= channel.poll()
                except RemoteError as error:
                    drop(key, str(error))
                    continue
                if channel.exited():
                    if channel.input_closed:
                        try:
                            result.replies[key] = channel.result()
                        except (RemoteError, Aborted) as error:
                            result.errors[key] = str(error)
                        active.pop(key)
                    else:
                        drop(key, channel.error_text() or "Цель завершила приём раньше конца потока")
            if not source_eof and active and max((c.pending_bytes for c in active.values()), default=0) < HIGH:
                data = source.read(READ)
                if data:
                    moved = True
                    for channel in active.values():
                        channel.queue(data)
                elif source.data_eof():
                    source_eof = True
                    moved = True
            for channel in active.values():
                moved |= channel.pump_send()
            if source_eof and not source_done and source.exited():
                source_done = True
                code = source.code()
                if code != 0:
                    result.source_error = source.error_text() or f"Источник завершился с кодом {code}"
                    for key in list(active):
                        drop(key, "Источник: " + result.source_error)
                else:
                    for channel in active.values():
                        channel.finish_input()
            if source_eof and not active and source_done:
                break
            if not active and not source_done:
                source.close()
                if not result.source_error and not result.replies:
                    result.source_error = ""
                break
            now = time.monotonic()
            for key, channel in list(active.items()):
                if channel.pending_bytes >= HIGH and now - channel.last_send > stall:
                    drop(key, "Цель перестала принимать данные")
            if moved:
                last_move = now
            elif now - last_move > idle:
                for key in list(active):
                    drop(key, "Передача остановилась: нет данных")
                result.source_error = result.source_error or "Источник перестал отвечать"
                break
            else:
                time.sleep(0.002)
        if source.progress is not None and on_progress is not None:
            on_progress(*source.progress)
        return result
    finally:
        source.close()
        for channel in targets.values():
            channel.close()
