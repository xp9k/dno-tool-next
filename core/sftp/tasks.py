"""Операции обмена файлами в рабочих потоках ядра: передача, удаление, листинг, файловые действия.

Каждая операция открывает и закрывает собственный SFTP-канал общего SSH-соединения
окна. Ход, сообщения журнала и вопрос о конфликте передаются колбэками, которые
служба превращает в события клиента. Операция хранит итог до конца потока.
"""

from __future__ import annotations

import os
import shutil
import stat
import threading
import time
from collections.abc import Callable
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

import paramiko

from core.commands.sftp_files import (
    FileEntry,
    OperationControl,
    TransferCancelled,
    atomic_download,
    atomic_local_copy,
    atomic_upload,
    describe_error,
    ensure_remote_dir,
    is_local_link,
    list_remote_dir,
    local_child,
    open_sftp_channel,
    remote_child,
    remote_stat,
    remove_remote_tree,
)


@dataclass(frozen=True)
class TransferItem:
    """Полные пути исходного и целевого объекта, независимые от окна."""

    source: str
    destination: str
    is_dir: bool = False


@dataclass
class OperationResult:
    """Итог с явными частичными ошибками, пропусками и отменой."""

    completed: int = 0
    skipped: int = 0
    errors: list[str] = field(default_factory=list)
    failed: int = 0
    cancelled: bool = False

    def add_error(self, message: str) -> None:
        """Считать все ошибки, сохраняя ограниченную выборку сообщений."""
        self.failed += 1
        if len(self.errors) < 100:
            self.errors.append(message)

    @property
    def success(self) -> bool:
        """Успех - нет ошибок и отмены."""
        return not self.cancelled and not self.errors

    @property
    def message(self) -> str:
        """Краткий итог для окна и журнала."""
        state = "Отменено" if self.cancelled else "Завершено"
        if self.errors and not self.cancelled:
            state = "Завершено с ошибками"
        summary = f"{state}. Выполнено: {self.completed}, пропущено: {self.skipped}, ошибок: {self.failed}"
        return summary + ("\n" + "\n".join(self.errors[:5]) if self.errors else "")

    def to_dict(self) -> dict[str, Any]:
        return {"completed": self.completed, "skipped": self.skipped, "failed": self.failed,
                "errors": list(self.errors), "cancelled": self.cancelled, "success": self.success,
                "message": self.message}


@dataclass
class ConflictRequest:
    """Вопрос клиенту «объект существует»; рабочий поток ждёт ответа."""

    source: str
    destination: str
    is_dir: bool
    ready: threading.Event = field(default_factory=threading.Event)
    decision: str = "cancel"
    apply_all: bool = False


class SftpTask:
    """Общий жизненный цикл операции: канал, отмена, срок, итог."""

    def __init__(self, transport: paramiko.Transport | None, *, remote: bool = True,
                 timeout: float | None = None) -> None:
        self.transport = transport
        self.remote = remote
        self.timeout = timeout
        self.result = OperationResult()
        self._cancel_event = threading.Event()
        self.control = OperationControl(self._cancel_event.is_set)
        self.sftp: Any = None
        self.description = "Подготовка..."
        self.badge = "Операция"
        self._decisions: dict[bool, str] = {}
        self._last_progress = 0.0
        self._last_log = 0.0
        # Колбэки вызываются из рабочего потока операции.
        self.on_progress: Callable[[int, str], None] = lambda percent, message: None
        self.on_log: Callable[[str], None] = lambda message: None
        self.on_conflict: Callable[[ConflictRequest], None] = lambda request: request.ready.set()

    @property
    def cancelled(self) -> bool:
        return self._cancel_event.is_set()

    def cancel(self) -> None:
        """Запросить остановку; сторож операции закрывает её собственный канал."""
        self._cancel_event.set()

    def run(self) -> None:
        """Выполнить операцию и закрыть её канал в том же потоке."""
        if self.timeout is not None:
            self.control.deadline = time.monotonic() + self.timeout
        try:
            self.control.check()
            if self.remote:
                if self.transport is None or not self.transport.is_active():
                    raise ConnectionError("Нет SSH-соединения")
                self.sftp = open_sftp_channel(self.transport, self.control)
                with self.control.watch(self.sftp.get_channel()):
                    self.perform()
            else:
                self.perform()
            self.control.check()
            if not self.result.errors:
                self.on_progress(100, self.result.message)
        except TransferCancelled:
            self.result.cancelled = True
        except Exception as exc:  # noqa: BLE001 - ошибка уходит в итог
            if self._cancel_event.is_set():
                self.result.cancelled = True
            else:
                self.result.add_error(describe_error(exc))
        finally:
            if self.sftp is not None:
                try:
                    self.sftp.close()
                except Exception:  # noqa: BLE001
                    pass
                self.sftp = None

    def perform(self) -> None:
        raise NotImplementedError

    def log_limited(self, message: str) -> None:
        """Не заваливать клиента сообщениями о каждом мелком файле."""
        now = time.monotonic()
        if now - self._last_log >= 0.15:
            self._last_log = now
            self.on_log(message)

    def allow_replace(self, source: str, destination: str, is_dir: bool) -> bool:
        """Одно решение о конфликте на тип объекта, если клиент выбрал «ко всем»."""
        decision = self._decisions.get(is_dir)
        if decision is None:
            request = ConflictRequest(source, destination, is_dir)
            self.on_conflict(request)
            while not request.ready.wait(0.1):
                self.control.check()
            self.control.check()
            decision = request.decision
            if request.apply_all and decision != "cancel":
                self._decisions[is_dir] = decision
        if decision == "cancel":
            raise TransferCancelled()
        if decision == "skip":
            self.result.skipped += 1
            return False
        return True

    def file_progress(self, name: str) -> Callable[[int, int], None]:
        """Ход файла не чаще раза в 150 мс независимо от числа файлов."""

        def callback(current: int, total: int) -> None:
            self.control.check()
            now = time.monotonic()
            if now - self._last_progress >= 0.15:
                self._last_progress = now
                self.on_progress(-1, f"{name}: {current}/{total} байт; готово {self.result.completed}")

        return callback


class TransferTask(SftpTask):
    """Рекурсивное копирование без предварительного обхода дерева."""

    def __init__(self, transport: paramiko.Transport | None, items: list[TransferItem], is_upload: bool, *,
                 local: bool = False) -> None:
        super().__init__(transport, remote=not local)
        self.items = tuple(items)
        self.local = local
        self.is_upload = is_upload
        self.badge = "Загрузка" if is_upload else "Скачивание"
        self.description = f"{self.badge}: {len(items)} объектов"

    def perform(self) -> None:
        self.on_progress(-1, self.description)
        for item in self.items:
            self._copy_item(item)

    def _copy_item(self, item: TransferItem) -> None:
        self.control.check()
        try:
            if self.local:
                self._local_copy(item.source, item.destination)
            elif self.is_upload:
                self._upload(item.source, item.destination)
            else:
                self._download(item.source, item.destination)
        except (TransferCancelled, TimeoutError):
            raise
        except Exception as exc:  # noqa: BLE001 - ошибка объекта не прерывает остальные
            self.control.check()
            message = f"{item.source} → {item.destination}: {describe_error(exc)}"
            self.result.add_error(message)
            self.log_limited(message)

    def _local_copy(self, source: str, destination: str) -> None:
        if is_local_link(source):
            self.result.skipped += 1
            self.log_limited(f"Пропущена ссылка: {source}")
            return
        directory = os.path.isdir(source)
        if not directory and not stat.S_ISREG(os.stat(source, follow_symlinks=False).st_mode):
            raise ValueError(f"Не поддерживается тип исходного файла: {source}")
        if directory and Path(destination).resolve().is_relative_to(Path(source).resolve()):
            raise ValueError("Нельзя скопировать каталог в самого себя")
        if is_local_link(destination):
            raise ValueError(f"Цель является ссылкой: {destination}")
        exists = os.path.lexists(destination)
        if exists:
            if os.path.isdir(destination) != directory:
                raise ValueError(f"Тип существующего объекта отличается: {destination}")
            if not self.allow_replace(source, destination, directory):
                return
        if directory:
            os.makedirs(destination, exist_ok=True)
            with os.scandir(source) as entries:
                for entry in entries:
                    self.control.check()
                    self._copy_item(TransferItem(entry.path, local_child(destination, entry.name)))
        else:
            atomic_local_copy(source, destination, self.control, replace=exists)
        self.result.completed += 1

    def _upload(self, source: str, destination: str) -> None:
        if is_local_link(source):
            self.result.skipped += 1
            self.log_limited(f"Пропущена ссылка: {source}")
            return
        source_stat = os.stat(source, follow_symlinks=False)
        directory = stat.S_ISDIR(source_stat.st_mode)
        existing = remote_stat(self.sftp, destination)
        if existing is not None:
            if bool(stat.S_ISDIR(existing.st_mode or 0)) != directory:
                raise ValueError(f"Тип существующего объекта отличается: {destination}")
            if stat.S_ISLNK(existing.st_mode or 0):
                raise ValueError(f"Целевой объект является ссылкой: {destination}")
            if not self.allow_replace(source, destination, directory):
                return
        if directory:
            ensure_remote_dir(self.sftp, destination)
            with os.scandir(source) as entries:
                for entry in entries:
                    self.control.check()
                    self._copy_item(TransferItem(entry.path, remote_child(destination, entry.name)))
            self.result.completed += 1
        elif stat.S_ISREG(source_stat.st_mode):
            atomic_upload(self.sftp, source, destination, self.file_progress(Path(source).name),
                          control=self.control, replace=existing is not None)
            self.result.completed += 1
        else:
            raise ValueError(f"Не поддерживается тип исходного файла: {source}")

    def _download(self, source: str, destination: str) -> None:
        attrs = self.sftp.lstat(source)
        mode = attrs.st_mode or 0
        if stat.S_ISLNK(mode):
            self.result.skipped += 1
            self.log_limited(f"Пропущена ссылка: {source}")
            return
        directory = stat.S_ISDIR(mode)
        if is_local_link(destination):
            raise ValueError(f"Целевой объект является ссылкой: {destination}")
        exists = os.path.lexists(destination)
        if exists:
            if os.path.isdir(destination) != directory:
                raise ValueError(f"Тип существующего объекта отличается: {destination}")
            if not self.allow_replace(source, destination, directory):
                return
        if directory:
            os.makedirs(destination, exist_ok=True)
            # До других запросов по каналу ответы read-ahead каталога выбираются целиком.
            entries = list(self.sftp.listdir_iter(source, read_aheads=16))
            for entry in entries:
                self.control.check()
                self._copy_item(TransferItem(remote_child(source, entry.filename),
                                             local_child(destination, entry.filename)))
            self.result.completed += 1
        else:
            if mode and not stat.S_ISREG(mode):
                raise ValueError(f"Не поддерживается тип исходного файла: {source}")
            atomic_download(self.sftp, source, destination, self.file_progress(Path(source).name),
                            control=self.control, replace=exists)
            self.result.completed += 1


class DeleteTask(SftpTask):
    """Удаление без следования ссылкам и точкам повторного анализа."""

    def __init__(self, transport: paramiko.Transport | None, paths: list[tuple[str, bool]], is_remote: bool) -> None:
        super().__init__(transport, remote=is_remote)
        self.paths = tuple(paths)
        self.badge = "Удаление"
        self.description = f"Удаление {len(paths)} объектов"

    def perform(self) -> None:
        for path, _ in self.paths:
            self.control.check()
            try:
                if self.remote:
                    self._remote_delete(path)
                else:
                    self._local_delete(path)
            except (TransferCancelled, TimeoutError):
                raise
            except Exception as exc:  # noqa: BLE001
                self.control.check()
                self.result.add_error(f"{path}: {describe_error(exc)}")

    def _local_delete(self, path: str) -> None:
        self.control.check()
        if is_local_link(path):
            try:
                os.unlink(path)
            except IsADirectoryError:
                os.rmdir(path)
            except PermissionError:
                if os.path.isdir(path):
                    os.rmdir(path)
                else:
                    raise
        elif os.path.isdir(path):
            with os.scandir(path) as entries:
                for entry in entries:
                    self._local_delete(entry.path)
            self.control.check()
            os.rmdir(path)
        else:
            os.remove(path)
        self.result.completed += 1
        self.file_progress(path)(self.result.completed, 0)

    def _remote_delete(self, path: str) -> None:
        def removed(item: str) -> None:
            self.result.completed += 1
            self.file_progress(item)(self.result.completed, 0)

        remove_remote_tree(self.sftp, path, self.control, removed)


class DirectoryTask(SftpTask):
    """Листинг каталога; отображаемый путь меняется только по успешному итогу."""

    def __init__(self, transport: paramiko.Transport | None, path: str, remote: bool) -> None:
        super().__init__(transport, remote=remote)
        self.path = path
        self.entries: list[FileEntry] = []
        self.normalized_path = path

    def perform(self) -> None:
        if self.remote:
            self.normalized_path, self.entries = list_remote_dir(self.sftp, self.path, self.control)
        else:
            self.normalized_path = os.path.abspath(self.path)
            with os.scandir(self.normalized_path) as entries:
                for entry in entries:
                    self.control.check()
                    attrs = entry.stat(follow_symlinks=False)
                    self.entries.append(FileEntry(entry.name, attrs.st_mode, attrs.st_size, attrs.st_mtime))


def read_remote_names(sftp: paramiko.SFTPClient, path: str) -> list[tuple[str, int]]:
    """Имена и числовые номера из /etc/passwd или /etc/group хоста; нечитаемый файл - пустой список."""
    try:
        with sftp.open(path, "r") as handle:
            text = handle.read(OWNER_TABLE_LIMIT).decode("utf-8", errors="replace")
    except OSError:
        return []
    names: list[tuple[str, int]] = []
    for line in text.splitlines():
        parts = line.split(":")
        if len(parts) < 3 or not parts[0] or parts[0][0] in "#+-":
            continue
        try:
            names.append((parts[0], int(parts[2])))
        except ValueError:
            continue
    return names


def resolve_remote_id(value: str, table: list[tuple[str, int]], kind: str) -> int:
    """Номер по имени из таблицы хоста; число принимается как есть."""
    value = value.strip()
    for name, number in table:
        if name == value:
            return number
    if value.isdecimal():
        return int(value)
    raise ValueError(f"{kind} не найден на хосте: {value}")


# Предел чтения /etc/passwd и /etc/group: настоящие файлы много меньше.
OWNER_TABLE_LIMIT = 4 * 1024 * 1024


class FileActionTask(SftpTask):
    """Короткие файловые действия: создать, переименовать, переместить, права, владелец."""

    def __init__(self, transport: paramiko.Transport | None, remote: bool, operation: str,
                 paths: list[tuple[str, str]], *, mode: int = 0o644, owner: str | None = None,
                 group: str | None = None) -> None:
        super().__init__(transport, remote=remote)
        self.operation = operation
        self.paths = tuple(paths)
        self.mode = mode
        # Владелец и группа: имя с хоста или число; None - не менять.
        self.owner = owner
        self.group = group
        self.badge = "Файлы"
        self.description = f"Файловая операция: {operation}"
        self.attributes: Any = None
        # Пользователи и группы хоста: только после stat удалённого файла.
        self.users: list[tuple[str, int]] = []
        self.groups: list[tuple[str, int]] = []

    def attributes_dict(self) -> dict[str, Any] | None:
        """Сведения о файле после stat: права и (у хоста) владелец, группа и их списки."""
        if self.attributes is None:
            return None
        info: dict[str, Any] = {"mode": getattr(self.attributes, "st_mode", None)}
        if not self.remote:
            return info
        uid = getattr(self.attributes, "st_uid", None)
        gid = getattr(self.attributes, "st_gid", None)
        info.update({
            "uid": uid, "gid": gid,
            "owner": next((name for name, number in self.users if number == uid), None),
            "group": next((name for name, number in self.groups if number == gid), None),
            "users": sorted(([name, number] for name, number in self.users), key=lambda row: (row[1], row[0])),
            "groups": sorted(([name, number] for name, number in self.groups), key=lambda row: (row[1], row[0])),
        })
        return info

    def perform(self) -> None:
        for source, destination in self.paths:
            self.control.check()
            if self.operation == "mkdir":
                if self.remote:
                    self.sftp.mkdir(destination)
                else:
                    os.mkdir(destination)
            elif self.operation == "create":
                if self.remote:
                    with self.sftp.open(destination, "wx"):
                        pass
                else:
                    with open(destination, "x", encoding="utf-8"):
                        pass
            elif self.operation in {"rename", "move"}:
                if self.remote:
                    if remote_stat(self.sftp, destination) is not None:
                        raise FileExistsError(f"Уже существует: {destination}")
                    self.sftp.rename(source, destination)
                else:
                    if os.path.lexists(destination):
                        raise FileExistsError(f"Уже существует: {destination}")
                    shutil.move(source, destination)
            elif self.operation == "stat":
                self.attributes = self.sftp.stat(source) if self.remote else os.stat(source)
                if self.remote:
                    self.users = read_remote_names(self.sftp, "/etc/passwd")
                    self.groups = read_remote_names(self.sftp, "/etc/group")
            elif self.operation == "chown":
                if not self.remote:
                    raise ValueError("Смена владельца доступна только для файлов хоста")
                self._chown(source)
            elif self.operation == "chmod":
                if self.remote:
                    self.sftp.chmod(source, self.mode)
                else:
                    os.chmod(source, self.mode)
            else:
                raise ValueError(f"Неизвестная файловая операция: {self.operation}")
            self.result.completed += 1

    def _chown(self, path: str) -> None:
        """Сменить владельца и группу; не названное остаётся прежним (SFTP задаёт обоих разом)."""
        if not (self.owner or "").strip() and not (self.group or "").strip():
            raise ValueError("Не указан ни владелец, ни группа")
        current = self.sftp.stat(path)
        uid = current.st_uid
        gid = current.st_gid
        if (self.owner or "").strip():
            uid = resolve_remote_id(self.owner or "", read_remote_names(self.sftp, "/etc/passwd"), "Пользователь")
        if (self.group or "").strip():
            gid = resolve_remote_id(self.group or "", read_remote_names(self.sftp, "/etc/group"), "Группа")
        self.sftp.chown(path, uid, gid)


def connect_session(device: Any, cancel: threading.Event) -> tuple[paramiko.SSHClient, paramiko.SFTPClient, str]:
    """Подключить SSH и SFTP окна; при ошибке и отмене ресурсы закрываются."""
    from core.commands.executor_base import create_ssh_client
    from core.commands.sftp_utils import open_sftp_with_diagnosis

    control = OperationControl(cancel.is_set)
    ssh = paramiko.SSHClient()
    sftp: paramiko.SFTPClient | None = None
    try:
        with control.watch(ssh):
            create_ssh_client(device, client=ssh)
            sftp = open_sftp_with_diagnosis(ssh, host=device.host, control=control)
            with control.watch(sftp.get_channel()):
                home = sftp.normalize(".")
        control.check()
        return ssh, sftp, home
    except BaseException:
        for resource in (sftp, ssh):
            if resource is not None:
                try:
                    resource.close()
                except (OSError, paramiko.SSHException):
                    pass
        raise
