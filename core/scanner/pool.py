"""Пул потоков сканера: ровно N потоков, задачи плоские (адрес или пара адрес-порт)."""

from __future__ import annotations

from concurrent.futures import Future
from typing import Any, Callable

from core.services.pools import TrackedThreadPoolExecutor


class ScannerPool(TrackedThreadPoolExecutor):
    """Учитываемый пул сканера: метка задачи (`metadata`) видна в мониторе ресурсов."""

    def __init__(self, max_workers: int, thread_name_prefix: str = "scanner", label: str = "",
                 ephemeral: bool = False) -> None:
        super().__init__(max_workers=max_workers, thread_name_prefix=thread_name_prefix,
                         label=label or "Сканер хостов", ephemeral=ephemeral)

    def submit(self, fn: Callable[..., Any], /, *args: Any, metadata: dict | None = None, **kwargs: Any) -> Future:
        return super().submit(fn, *args, metadata=metadata, **kwargs)
