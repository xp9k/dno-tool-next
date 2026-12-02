"""Владельцы ядра, запущенного программой: ядро живёт, пока работает хотя бы один из них.

Программа (клиент) запускает ядро с `--owner-pid <свой PID>`, когда службы нет или она
отключена. Другой клиент, подключившийся к такому ядру (второй администратор на той же
машине), сообщает свой PID заголовком `X-Client-Pid` потока событий и тоже становится
владельцем. Процесс опознаётся по PID и времени запуска: PID, занятый позже другим
процессом, владельцем не считается.
"""

from __future__ import annotations

import logging
import threading

import psutil

log = logging.getLogger(__name__)


def _identity(pid: int) -> tuple[int, float] | None:
    """(PID, время запуска) живого процесса или None."""
    try:
        process = psutil.Process(pid)
        if process.status() == psutil.STATUS_ZOMBIE:
            return None
        return pid, process.create_time()
    except (psutil.Error, ValueError, OverflowError):
        return None


def _alive(identity: tuple[int, float]) -> bool:
    current = _identity(identity[0])
    return current is not None and abs(current[1] - identity[1]) < 1.0


class OwnerWatch:
    """Набор процессов-владельцев; alive() - жив ли хотя бы один."""

    def __init__(self) -> None:
        self._lock = threading.Lock()
        self._owners: set[tuple[int, float]] = set()

    def add(self, pid: int) -> bool:
        """Добавить владельца; False - процесса с таким PID нет."""
        identity = _identity(pid) if pid > 0 else None
        if identity is None:
            return False
        with self._lock:
            if identity not in self._owners:
                self._owners.add(identity)
                log.info("Владелец ядра: процесс %s", pid)
        return True

    def alive(self) -> bool:
        with self._lock:
            owners = list(self._owners)
        living = {owner for owner in owners if _alive(owner)}
        with self._lock:
            self._owners &= living | (self._owners - set(owners))
            return bool(self._owners)

    def pids(self) -> list[int]:
        with self._lock:
            return sorted(pid for pid, _started in self._owners)
