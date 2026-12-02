"""Блокировка единственного экземпляра ядра на каталог данных.

Блокировка файла снимается операционной системой при завершении процесса, в том
числе аварийном, поэтому «зависших» блокировок не бывает.
"""

from __future__ import annotations

import os
from pathlib import Path
from typing import Any


class InstanceLock:
    def __init__(self, path: Path, *, identity: Any = None) -> None:
        self._path = path
        self._fd: int | None = None
        # Чьими правами создаётся файл блокировки (SessionUser пользователя или процесс).
        self._identity = identity

    @property
    def path(self) -> Path:
        return self._path

    @property
    def held(self) -> bool:
        return self._fd is not None

    def acquire(self) -> bool:
        """Взять блокировку; False, если её держит другой процесс."""
        from core import session_user

        with session_user.as_identity(self._identity):
            self._path.parent.mkdir(parents=True, exist_ok=True)
            fd = os.open(self._path, os.O_RDWR | os.O_CREAT, 0o600)
        try:
            if os.name == "nt":
                import msvcrt

                # Блокируется первый байт; файл может быть пустым, это допустимо.
                msvcrt.locking(fd, msvcrt.LK_NBLCK, 1)
            else:
                import fcntl

                fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError:
            os.close(fd)
            return False
        self._fd = fd
        try:
            os.ftruncate(fd, 0)
            os.write(fd, str(os.getpid()).encode("ascii"))
        except OSError:
            pass  # PID в файле только для человека, блокировка уже взята.
        return True

    def release(self) -> None:
        fd, self._fd = self._fd, None
        if fd is None:
            return
        try:
            if os.name == "nt":
                import msvcrt

                os.lseek(fd, 0, os.SEEK_SET)
                msvcrt.locking(fd, msvcrt.LK_UNLCK, 1)
            else:
                import fcntl

                fcntl.flock(fd, fcntl.LOCK_UN)
        except OSError:
            pass
        finally:
            os.close(fd)
