"""Общий журнал шагов агента и локальной консоли."""

from __future__ import annotations

import time
from typing import Any, Callable


journal: list[str] = []
# Весь журнал сеанса (для файла журнала на разделе EFI) и номер первой строки, ещё не записанной в файл.
history: list[str] = []
HISTORY_LIMIT = 20000
# Получатели каждой новой строки (журнал задания пишет их в свой файл).
hooks: list[Callable[[str], None]] = []


def record(message: str) -> None:
    line = time.strftime("%H:%M:%S ") + message
    journal.append(line)
    del journal[:-300]
    history.append(time.strftime("%Y-%m-%d ") + line)
    del history[:-HISTORY_LIMIT]
    for hook in list(hooks):
        try:
            hook(line)
        except Exception:  # noqa: BLE001 - журнал не должен ронять консоль
            pass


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
