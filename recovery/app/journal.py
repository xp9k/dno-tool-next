"""Общий журнал шагов агента и локальной консоли."""

from __future__ import annotations

import threading
import time
import traceback
from typing import Any, Callable


journal: list[str] = []
# Весь журнал сеанса (для файла журнала на разделе EFI). Строки сверх HISTORY_LIMIT отбрасываются с начала,
# history_start - сквозной номер первой хранимой строки: номера остальных от обрезки не меняются.
history: list[str] = []
history_start = 0
HISTORY_LIMIT = 20000
_lock = threading.Lock()
# Получатели каждой новой строки (журнал задания пишет их в свой файл).
hooks: list[Callable[[str], None]] = []


def _keep(lines: list[str]) -> None:
    """Строки в history (под _lock)."""
    global history_start
    history.extend(lines)
    extra = len(history) - HISTORY_LIMIT
    if extra > 0:
        del history[:extra]
        history_start += extra


def record(message: str) -> None:
    line = time.strftime("%H:%M:%S ") + message
    with _lock:
        journal.append(line)
        del journal[:-300]
        _keep([time.strftime("%Y-%m-%d ") + line])
    for hook in list(hooks):
        try:
            hook(line)
        except Exception:  # noqa: BLE001 - журнал не должен ронять консоль
            pass


def detail(lines: list[str]) -> None:
    """Подробности только для файла сеанса (трассировка сбоя): на экран консоли и в журнал задания не идут."""
    stamp = time.strftime("%Y-%m-%d %H:%M:%S ")
    with _lock:
        _keep([stamp + "    " + str(line).rstrip() for line in lines if str(line).strip()])


def since(number: int) -> tuple[list[str], int, int]:
    """Строки history со сквозного номера number: (строки, номер следующей, сколько строк до них уже отброшено)."""
    with _lock:
        start = max(number, history_start)
        return history[start - history_start:], history_start + len(history), start - number


def failure(title: str, kind: Any, value: BaseException, tb: Any) -> None:
    """Необработанное исключение: строка в журнал, трассировка - в файл сеанса."""
    record(f"{title}: {kind.__name__}: {value}")
    detail("".join(traceback.format_exception(kind, value, tb)).splitlines())


def install_excepthook() -> None:
    """Необработанные исключения потоков - в журнал сеанса (иначе их не видно: stderr консоли идёт
    в /run/recovery.log)."""
    def hook(args: threading.ExceptHookArgs) -> None:
        if args.exc_type is SystemExit or args.exc_value is None:
            return
        failure("Сбой потока " + (args.thread.name if args.thread else "?"), args.exc_type, args.exc_value,
                args.exc_traceback)

    threading.excepthook = hook


# Текст выполняемых шагов операции по номеру: итог шага называет, что было сделано.
step_names: dict[int, str] = {}


def step_record(index: Any, state: str, text: str = "") -> None:
    """Отметка шага операции (step_mark скрипта хоста) строкой журнала, понятной человеку."""
    try:
        number = int(index)
    except (TypeError, ValueError):
        number = -1
    title = f"Шаг {number + 1}" if number >= 0 else "Шаг"
    if state == "running":
        step_names[number] = text
        record(f"{title}: {text}" if text else title)
    elif state == "done":
        name = step_names.pop(number, "")
        record(f"{title} выполнен" + (f": {name}" if name else ""))
    elif state == "failed":
        name = step_names.pop(number, "")
        record(f"{title} не выполнен" + (f" ({name})" if name else "") + f": {text or 'причина неизвестна'}")
    else:
        record(f"{title}: {state} {text}".strip())
