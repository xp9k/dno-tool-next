"""Отменяемая загрузка завершённой удалённой записи по SFTP.

Файл пишется во временный каталог рядом с целью и публикуется без замены
существующего, только если удалённый файл не менялся во время загрузки.
"""

from __future__ import annotations

import copy
import os
import shutil
import tempfile
import threading
from core.context import CtxThread
import time
from contextlib import suppress
from pathlib import Path
from typing import Callable

from core.commands.device import Device
from core.session_user import SessionUser, as_user

_ACTIVE: set[str] = set()
_ACTIVE_LOCK = threading.Lock()


def _publish(staging: Path, target: Path) -> None:
    """Опубликовать файл, не заменяя существующий."""
    if os.name == "nt":
        os.rename(staging, target)
    else:
        os.link(staging, target)


class RecordingDownload:
    def __init__(self, device: Device, remote_path: str, target: str,
                 progress: Callable[[int], None], owner: SessionUser | None = None) -> None:
        self.owner = owner
        self.device = copy.deepcopy(device)
        self.remote_path = remote_path
        self.target = Path(target).absolute()
        self.progress = progress
        self.cancelled = threading.Event()
        self.output = ""
        self.error = ""

    def cancel(self) -> None:
        self.cancelled.set()

    def _check(self) -> None:
        if self.cancelled.is_set():
            raise InterruptedError("Загрузка отменена")

    def _verify_media(self, path: Path) -> None:
        """Загруженный файл должен читаться как медиа: видео или звук и ненулевая длительность."""
        from core.media.service import get_media_service
        from core.media.types import MediaOperationError, OperationContext

        try:
            metadata = get_media_service().probe(str(path), OperationContext.with_timeout(30, self.cancelled))
        except MediaOperationError:
            metadata = None
        if (not metadata or not (metadata.get("has_video") or metadata.get("has_audio"))
                or float(metadata.get("duration", 0)) <= 0):
            raise ValueError("Загруженный файл не прошёл проверку медиа. Дождитесь завершения записи.")

    def run(self) -> None:
        from core.media.service import get_media_service
        from core.media.types import MediaOperationError

        # Медиабиблиотеки открываются с правами ядра: от имени пользователя их каталог закрыт.
        try:
            get_media_service().preload()
        except MediaOperationError:
            pass  # проверка файла сообщит о том же сама
        # Файл загрузки и временный каталог создаются от имени пользователя клиента (ядро может быть root).
        with as_user(self.owner):
            self._run()

    def _run(self) -> None:
        import paramiko

        from core.commands.executor_base import create_ssh_client

        client = sftp = None
        done = threading.Event()
        deadline = time.monotonic() + 3600
        key = os.path.normcase(str(self.target))

        def interrupt() -> None:
            while not done.wait(0.05):
                if self.cancelled.is_set() or time.monotonic() >= deadline:
                    if client is not None:
                        client.close()
                    return

        watcher = CtxThread(target=interrupt, name="recording-download-watch", daemon=True)
        watcher.start()
        leased = False
        try:
            with _ACTIVE_LOCK:
                if key in _ACTIVE:
                    raise ValueError("В этот файл уже идёт загрузка.")
                _ACTIVE.add(key)
                leased = True
            if self.target.exists():
                raise ValueError("Файл уже существует. Выберите другое имя.")
            self._check()
            client = paramiko.SSHClient()
            create_ssh_client(self.device, client=client, connect_timeout=5)
            self._check()
            sftp = client.open_sftp()
            sftp.get_channel().settimeout(5)
            before = sftp.stat(self.remote_path)
            if not before.st_size or before.st_size <= 0:
                raise ValueError("Удалённая запись пуста.")
            if shutil.disk_usage(self.target.parent).free < before.st_size + 8 * 1048576:
                raise ValueError("Недостаточно места для загрузки записи.")
            with tempfile.TemporaryDirectory(prefix=".dno-download-", dir=self.target.parent) as job:
                staging = Path(job) / self.target.name
                with sftp.open(self.remote_path, "rb") as source, staging.open("wb") as output:
                    size = 0
                    while True:
                        self._check()
                        if time.monotonic() >= deadline:
                            raise TimeoutError("Истекло время загрузки записи")
                        chunk = source.read(256 * 1024)
                        if not chunk:
                            break
                        size += len(chunk)
                        if size > before.st_size:
                            raise ValueError("Удалённая запись ещё изменяется. Дождитесь завершения.")
                        output.write(chunk)
                        self.progress(min(98, int(size / before.st_size * 98)))
                    output.flush()
                    os.fsync(output.fileno())
                after = sftp.stat(self.remote_path)
                if size != before.st_size or (before.st_size, before.st_mtime) != (after.st_size, after.st_mtime):
                    raise ValueError("Удалённый файл изменился при загрузке; результат не опубликован.")
                self._check()
                self._verify_media(staging)
                self._check()
                _publish(staging, self.target)
                self.output = str(self.target)
                self.progress(100)
        except Exception as error:  # noqa: BLE001 - ошибка публикуется после завершения потока
            self.error = "Загрузка отменена" if self.cancelled.is_set() else str(error)
        finally:
            done.set()
            watcher.join(1)
            if leased:
                with _ACTIVE_LOCK:
                    _ACTIVE.discard(key)
            if sftp is not None:
                with suppress(Exception):
                    sftp.close()
            if client is not None:
                with suppress(Exception):
                    client.close()
