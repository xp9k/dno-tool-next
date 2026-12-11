"""Общий журнал шагов агента и локальной консоли."""

from __future__ import annotations

import time
from typing import Any


journal: list[str] = []


def record(message: str) -> None:
    journal.append(time.strftime("%H:%M:%S ") + message)
    del journal[:-300]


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
