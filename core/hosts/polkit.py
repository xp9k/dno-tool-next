"""Редактор политик Polkit в ядре: чтение .policy по SFTP и запись одного действия через sudo.

Чтение идёт в фоне по запросу окна (`load`), ход и итог - события
`polkit.progress` {percent, message} и `polkit.loaded` {policies, warning} (у обоих
`client_id` и `load_id`). Запись одного действия - синхронный запрос (не дольше 30 с).
"""

from __future__ import annotations

import json
import logging
import stat
import threading
from core.context import CtxThread, CtxTimer
import time
import uuid
import xml.etree.ElementTree as ET
from typing import Any, Callable

import paramiko

from core.commands.device import Device
from core.errors import Invalid, NotFound
from core.hosts.polkit_policy import MAX_POLICY_BYTES, PERMISSION_VALUES, POLKIT_ACTIONS_DIR, PolkitPolicy

log = logging.getLogger(__name__)

PROGRESS_EVENT = "polkit.progress"
LOADED_EVENT = "polkit.loaded"


def _open_sftp(client: paramiko.SSHClient) -> paramiko.SFTPClient:
    channel = client.get_transport().open_session(timeout=10)
    channel.settimeout(10)
    # invoke_subsystem ожидает ответ сервера без учёта Channel.settimeout.
    deadline = CtxTimer(10, channel.close)
    deadline.daemon = True
    deadline.start()
    try:
        channel.invoke_subsystem("sftp")
        return paramiko.SFTPClient(channel)
    except Exception:
        channel.close()
        raise
    finally:
        deadline.cancel()


def load_policies(device: Device, progress: Callable[[int, str], None],
                  cancelled: Callable[[], bool]) -> tuple[dict[str, dict], str] | None:
    """Политики всех .policy одной SFTP-сессией; None - отменено."""
    from core.commands.ssh import SSHWorker

    client = None
    sftp = None
    try:
        progress(5, "Подключение к хосту...")
        client = SSHWorker().get_client(device)
        if cancelled():
            return None
        progress(15, "Получение списка .policy файлов...")
        sftp = _open_sftp(client)
        files = sorted(
            (entry for entry in sftp.listdir_attr(POLKIT_ACTIONS_DIR)
             if entry.filename.endswith(".policy")
             and "/" not in entry.filename and "\\" not in entry.filename
             and (stat.S_ISREG(entry.st_mode or 0) or stat.S_ISLNK(entry.st_mode or 0))),
            key=lambda entry: entry.filename,
        )
        policies: dict[str, dict] = {}
        errors = []
        for index, entry in enumerate(files):
            if cancelled():
                return None
            progress(20 + 75 * index // len(files), f"Чтение {entry.filename} ({index + 1}/{len(files)})...")
            path = f"{POLKIT_ACTIONS_DIR}/{entry.filename}"
            try:
                if (entry.st_size or 0) > MAX_POLICY_BYTES:
                    raise ValueError("Файл превышает 4 МиБ")
                with sftp.open(path, "rb") as stream:
                    content = bytearray()
                    while len(content) <= MAX_POLICY_BYTES:
                        if cancelled():
                            return None
                        chunk = stream.read(min(65536, MAX_POLICY_BYTES + 1 - len(content)))
                        if not chunk:
                            break
                        content.extend(chunk)
                if len(content) > MAX_POLICY_BYTES:
                    raise ValueError("Файл превышает 4 МиБ")
                parsed = PolkitPolicy.parse(ET.fromstring(content))
                for action_id in parsed:
                    if action_id in policies:
                        raise ValueError(f"Повторяющийся action: {action_id}")
                for data in parsed.values():
                    data["_source_file"] = path
                policies.update(parsed)
            except (OSError, ValueError, ET.ParseError) as error:
                errors.append(f"{entry.filename}: {error}")
        progress(100, "Готово")
        warning = f"Не загружено файлов: {len(errors)}\n" + "\n".join(errors[:20]) if errors else ""
        return policies, warning
    finally:
        try:
            if sftp is not None:
                sftp.close()
        finally:
            if client is not None:
                client.close()


def save_policy(device: Device, action_id: str, source_file: str, defaults: dict, expected: dict) -> tuple[bool, str]:
    """Записать defaults одного действия тем же скриптом, что даёт команда окна."""
    from core.commands.executor_base import get_credentials
    from core.commands.ssh import SSHWorker
    from core.commands.sudo_utils import should_use_sudo, wrap_sudo_cmd

    client = None
    try:
        client = SSHWorker().get_client(device)
        command = PolkitPolicy.update_command(source_file, action_id, defaults, expected)
        password = None
        if client.get_transport().get_username() != "root":
            if should_use_sudo(device):
                password = get_credentials(device, use_key=False).password
                # Без пароля разрешён только NOPASSWD: интерактивного ожидания нет.
                command = wrap_sudo_cmd(command, True) if password is not None else f"sudo -n -- {command}"
            else:
                command = f"sudo -n -- {command}"
        stdin, stdout, stderr = client.exec_command(command, timeout=30)
        channel = stdout.channel
        try:
            if password is not None:
                stdin.write(password + "\n")
                stdin.flush()
            channel.shutdown_write()
            output, errors = bytearray(), bytearray()
            deadline = time.monotonic() + 30
            # Оба потока читаются до recv_exit_status: большой stderr не блокирует SSH.
            while True:
                if time.monotonic() >= deadline:
                    return False, "Таймаут сохранения. Проверьте файл на хосте и обновите список"
                for ready, read, target in ((channel.recv_ready, channel.recv, output),
                                            (channel.recv_stderr_ready, channel.recv_stderr, errors)):
                    if ready():
                        target.extend(read(65536))
                if len(output) + len(errors) > 1024 * 1024:
                    return False, "Слишком большой ответ удалённой команды"
                if channel.exit_status_ready() and not channel.recv_ready() and not channel.recv_stderr_ready():
                    break
                time.sleep(0.01)
            status = channel.recv_exit_status()
            if status != 0:
                return False, errors.decode("utf-8", errors="replace").strip() or f"Код завершения: {status}"
            backup = json.loads(output.decode("utf-8")).get("backup", "")
            message = f"Политика {action_id} сохранена."
            if backup:
                message += f"\nРезервная копия: {backup}"
            return True, message
        finally:
            channel.close()
            stdin.close()
            stdout.close()
            stderr.close()
    except Exception as error:  # noqa: BLE001 - причина показывается окну
        log.error("Ошибка сохранения Polkit: %s", error)
        return False, str(error)
    finally:
        if client is not None:
            client.close()


class _Load:
    def __init__(self, load_id: str, client_id: str) -> None:
        self.load_id = load_id
        self.client_id = client_id
        self.cancelled = threading.Event()


class PolkitService:
    def __init__(self, publish: Callable[[str, dict], Any], hosts: Callable[[str], dict]) -> None:
        self._publish = publish
        self._hosts = hosts
        self._lock = threading.Lock()
        self._loads: dict[str, _Load] = {}

    def _device(self, iid: str) -> Device:
        try:
            return Device.from_host(self._hosts(iid))
        except Exception:  # noqa: BLE001 - хоста нет в списке
            raise NotFound("Хост не найден") from None

    @staticmethod
    def permissions() -> dict[str, Any]:
        return {"values": [[key, label] for key, label in PERMISSION_VALUES.items()]}

    def load(self, client_id: str, iid: str) -> dict[str, Any]:
        device = self._device(iid)
        load = _Load(uuid.uuid4().hex, client_id)
        with self._lock:
            self._loads[load.load_id] = load
        CtxThread(target=self._run, args=(load, device), daemon=True, name="polkit-load").start()
        return {"load_id": load.load_id}

    def cancel(self, load_id: str) -> bool:
        with self._lock:
            load = self._loads.get(load_id)
        if load is None:
            return False
        load.cancelled.set()
        return True

    def cancel_client(self, client_id: str) -> None:
        with self._lock:
            loads = [item for item in self._loads.values() if item.client_id == client_id]
        for load in loads:
            load.cancelled.set()

    def stop(self) -> None:
        with self._lock:
            loads = list(self._loads.values())
        for load in loads:
            load.cancelled.set()

    def _run(self, load: _Load, device: Device) -> None:
        def progress(percent: int, message: str) -> None:
            if not load.cancelled.is_set():
                self._publish(PROGRESS_EVENT, {"client_id": load.client_id, "load_id": load.load_id,
                                               "percent": percent, "message": message})

        try:
            result = load_policies(device, progress, load.cancelled.is_set)
            policies, warning = result if result is not None else ({}, "")
        except Exception as error:  # noqa: BLE001 - причина показывается окну
            log.error("Ошибка загрузки Polkit: %s", error)
            policies, warning = {}, str(error)
        with self._lock:
            self._loads.pop(load.load_id, None)
        if not load.cancelled.is_set():
            self._publish(LOADED_EVENT, {"client_id": load.client_id, "load_id": load.load_id,
                                         "policies": policies, "warning": warning})

    def save(self, iid: str, body: dict[str, Any]) -> dict[str, Any]:
        device = self._device(iid)
        action = str(body.get("action") or "")
        source = str(body.get("source_file") or "")
        defaults, expected = body.get("defaults"), body.get("expected")
        if not action or not source or not isinstance(defaults, dict) or not isinstance(expected, dict):
            raise Invalid("Нужны action, source_file, defaults и expected")
        ok, message = save_policy(device, action, source, defaults, expected)
        return {"ok": ok, "message": message}

    @staticmethod
    def command(body: dict[str, Any]) -> dict[str, Any]:
        """Команда для терминала: sudo спросит пароль сам, секретов в команде нет."""
        defaults, expected = body.get("defaults"), body.get("expected")
        if not isinstance(defaults, dict) or not isinstance(expected, dict):
            raise Invalid("Нужны defaults и expected")
        command = PolkitPolicy.update_command(str(body.get("source_file") or ""), str(body.get("action") or ""),
                                              defaults, expected)
        return {"command": f"sudo -- {command}"}
