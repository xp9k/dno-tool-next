"""Пользователь Windows для службы: SID, профиль и токен имперсонации.

Служба работает от SYSTEM. Файлы пользователя (база, config.conf, ключи) она открывает с токеном
этого пользователя: поток на время блока принимает его права (`enter`), а работа со своими
данными службы внутри такого блока возвращается к SYSTEM (`suspend`). Токен получен брокером от
клиента канала (core/service/broker_win.py).
"""

from __future__ import annotations

import contextlib
from collections.abc import Iterator
from dataclasses import dataclass, field

from core.service import winapi


@dataclass(eq=False)
class WinUser:
    sid: str
    name: str
    home: str
    token: int | None = field(default=None, repr=False)
    # Для общего кода с SessionUser (Linux): у пользователя Windows их нет.
    uid: None = None
    gid: int = 0

    def enter(self) -> contextlib.AbstractContextManager[None]:
        """Поток работает с правами пользователя."""
        return winapi.thread_token(self.token)

    @contextlib.contextmanager
    def suspend(self) -> Iterator[None]:
        """Внутри блока enter: вернуться к правам процесса (SYSTEM), затем снова к пользователю."""
        with winapi.thread_token(None):
            yield

    def groups(self) -> list[int]:
        return []

    def close(self) -> None:
        token, self.token = self.token, None
        winapi.close(token)
