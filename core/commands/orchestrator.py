"""Оркестратор выполнения задачи на хостах.

Сигналы Qt заменены колбэками `CommandEvents`; исполнители SSH/SFTP/local получают
объект с атрибутами `progress_update`, `input_requested`, `input_wait_changed` и
методом `emit`, как у сигналов Qt.

Пул - ровно `execution.thread_count` потоков (задачи пакетные:
им доступно ровно `size`), хосты сверх лимита ждут в очереди.
"""

from __future__ import annotations

import logging
import threading
from collections.abc import Callable
from concurrent.futures import CancelledError, ThreadPoolExecutor, as_completed
from dataclasses import dataclass
from typing import Any

from core.commands.constants import COMMAND_OUTPUT_HEAD_CHARS, COMMAND_OUTPUT_TAIL_CHARS
from core.commands.device import Device
from core.commands.env import config
from core.commands.executor_base import BaseCommandExecutor
from core.commands.local import LocalWorker
from core.commands.model import Command, CommandType
from core.commands.output_stream import BoundedOutput
from core.commands.params import command_param_replacer
from core.commands.sftp import SFTPWorker
from core.commands.ssh import SSHWorker
from core.commands.ssh_steps import SshStepRunner
from core.services.pools import TrackedThreadPoolExecutor
from core.session_user import SessionUser, as_user

logger = logging.getLogger(__name__)

ABORTED_TEXT = "Прервано пользователем"


@dataclass
class CommandEvents:
    """Колбэки выполнения; вызываются из рабочих потоков."""

    device_started: Callable[[Device], None]
    progress: Callable[[Device, str], None]
    input_wait_changed: Callable[[Device, bool], None]
    result: Callable[[Device, bool, str], None]
    # Начало шага задачи (шаг до подстановки параметров); нужен веб-интерфейсу.
    command_started: Callable[[Device, Command], None] | None = None


class _Signal:
    """Объект с методом emit, как сигнал Qt, для перенесённых исполнителей."""

    def __init__(self, callback: Callable[..., None]) -> None:
        self._callback = callback

    def emit(self, *args: Any) -> None:
        try:
            self._callback(*args)
        except Exception:  # noqa: BLE001 - получатель не должен ронять выполнение
            logger.exception("Ошибка обработчика события выполнения")


class _ProgressSink:
    def __init__(self, events: CommandEvents) -> None:
        self.progress_update = _Signal(events.progress)
        self.input_wait_changed = _Signal(events.input_wait_changed)
        # Прежний сигнал входа в ожидание: получатель обходится input_wait_changed.
        self.input_requested = _Signal(lambda _device: None)


class CommandRun:
    """Выполнение одной задачи на списке хостов."""

    def __init__(
        self,
        devices: list[Device],
        commands: list[Command],
        timeout: float,
        events: CommandEvents,
        *,
        params: dict[str, Any] | None = None,
        session: bool = False,
        desktop_session: bool = False,
        thread_count: int | None = None,
        executor: Any = None,
        web_output: bool = False,
    ) -> None:
        self.devices = devices
        self.commands = commands
        self.timeout = timeout
        self.params = params or {}
        # Флаг задачи session: вся задача в общем shell.
        self.session = bool(session)
        if type(desktop_session) is not bool:
            raise ValueError("desktop_session должен быть boolean")
        self.desktop_session = desktop_session
        self._events = events
        self._sink = _ProgressSink(events)
        self._thread_count = thread_count
        # Пользователь клиента: задание выполняется от его имени, когда ядро работает от root.
        self.owner: SessionUser | None = None
        # Общий пул (веб-задания делят лимит потоков); без него - свой пул на запуск.
        self._shared_executor = executor
        # Вывод для веб-интерфейса: шаги общего shell без заголовков, каждая часть с
        # переводом строки, сбой шага дописывается к уже накопленному выводу хоста.
        self._web_output = web_output
        self._abort_event = threading.Event()
        self._active_executors: set[BaseCommandExecutor] = set()
        self._active_ssh_workers: dict[str, SSHWorker] = {}
        self._executor_lock = threading.Lock()
        self._futures: set[Any] = set()

    @property
    def is_aborting(self) -> bool:
        return self._abort_event.is_set()

    def execute(self) -> None:
        """Выполнить задачу на всех хостах; возвращается после последнего итога."""
        logger.info("CommandRun: запуск для %s устройств", len(self.devices))
        with self._executor_lock:
            self._active_executors.clear()
            self._active_ssh_workers.clear()

        if self.is_aborting:
            for device in self.devices:
                self._events.result(device, False, ABORTED_TEXT)
            return

        size = self._thread_count or int(config.app.execution.thread_count)
        own = None
        if self._shared_executor is None:
            own = TrackedThreadPoolExecutor(max_workers=max(1, size), thread_name_prefix="command",
                                            label="Команды", ephemeral=True)
        executor = self._shared_executor or own
        try:
            future_to_device = {}
            for device in self.devices:
                if self.is_aborting:
                    break
                try:
                    future = executor.submit(
                        self._execute_owned, device, self.commands, self.timeout,
                        metadata={"type": "command", "host": device.host, "device": device.name},
                    )
                except RuntimeError as error:
                    self._events.result(device, False, str(error))
                    continue
                future_to_device[future] = device
                with self._executor_lock:
                    self._futures.add(future)
                if self.is_aborting:
                    future.cancel()

            # Хосты, не попавшие в пул из-за отмены, тоже получают итог.
            submitted = {id(d) for d in future_to_device.values()}
            for device in self.devices:
                if id(device) not in submitted:
                    self._events.result(device, False, ABORTED_TEXT)

            for future in as_completed(future_to_device):
                device = future_to_device.pop(future)
                with self._executor_lock:
                    self._futures.discard(future)
                try:
                    final_output, success = future.result()
                    if not success and not final_output:
                        final_output = "Неизвестная ошибка"
                    self._events.result(device, success, final_output)
                except CancelledError:
                    self._events.result(device, False, ABORTED_TEXT)
                except Exception as error:  # noqa: BLE001 - итог хоста с текстом ошибки
                    message = f"Ошибка выполнения команд на {device.host}: {error}"
                    logger.info(message)
                    self._events.result(device, False, message)
        finally:
            if own is not None:
                own.shutdown(wait=True)

        with self._executor_lock:
            self._active_executors.clear()
            self._futures.clear()
        logger.info("CommandRun: выполнение завершено")

    def _run_step(self, cmd: Command, device: Device, ssh_steps: SshStepRunner, sftp_worker: SFTPWorker,
                  local_worker: LocalWorker, timeout: float, overall: float) -> tuple[str, bool]:
        command_text = command_param_replacer.replace(cmd.text, device, self.params)
        processed_cmd = Command({**cmd.to_dict(), "text": command_text})
        if self._events.command_started is not None:
            try:
                self._events.command_started(device, cmd)
            except Exception:  # noqa: BLE001 - получатель не должен ронять выполнение
                logger.exception("Ошибка обработчика начала шага")
        if cmd.commandType == CommandType.SSH:
            tag = "" if self._web_output else cmd.text[:60]
            return ssh_steps.run(processed_cmd, overall if self.session else timeout, tag=tag)
        if cmd.commandType == CommandType.SFTP:
            return sftp_worker.execute(device, processed_cmd.text, timeout, params_replaced=True)
        if cmd.commandType == CommandType.LOCAL:
            return local_worker.execute(device, processed_cmd.text, timeout, params_replaced=True)
        return f"Неизвестный тип команды: {cmd.commandType}", False

    def _execute_owned(self, device: Device, commands: list[Command], timeout: float) -> tuple[str, bool]:
        """Хост выполняется от имени пользователя клиента (ядро от root): локальные файлы и команды его."""
        with as_user(self.owner):
            return self._execute_on_device(device, commands, timeout)

    def _execute_on_device(
        self, device: Device, commands: list[Command], timeout: float
    ) -> tuple[str, bool]:
        if self.is_aborting:
            return ABORTED_TEXT, False

        self._events.device_started(device)

        ssh_worker = SSHWorker(progress_callback=self._sink)
        ssh_worker.abort_check = lambda: self.is_aborting
        sftp_worker = SFTPWorker(progress_callback=self._sink)
        local_worker = LocalWorker(progress_callback=self._sink)

        with self._executor_lock:
            # abort() ставит флаг до захвата блокировки: либо он виден здесь,
            # либо abort() дождётся блокировки и увидит новых исполнителей.
            if self.is_aborting:
                for executor in (ssh_worker, sftp_worker, local_worker):
                    executor.abort()
            else:
                self._active_executors.update((ssh_worker, sftp_worker, local_worker))
                self._active_ssh_workers[device.iid] = ssh_worker

        ssh_steps = SshStepRunner(
            device,
            ssh_worker,
            session=self.session,
            desktop_session=self.desktop_session,
            start_timeout=timeout,
            abort_check=lambda: self.is_aborting,
            progress_cb=(lambda d, m: self._sink.progress_update.emit(d, m + "\n")) if self._web_output
            else (lambda d, m: self._sink.progress_update.emit(d, m)),
        )

        try:
            output_all = BoundedOutput(COMMAND_OUTPUT_HEAD_CHARS, COMMAND_OUTPUT_TAIL_CHARS)
            success = True

            # Таймаут session-задачи: max(task.timeout, N_ssh * per).
            n_ssh = sum(1 for c in commands if c.commandType == CommandType.SSH)
            per_step = timeout or config.app.ssh.command_timeout
            overall = max(per_step, n_ssh * config.app.ssh.command_timeout)

            for cmd in commands:
                if self._web_output and self.is_aborting:
                    if output_all:
                        output_all.append("\n")
                    output_all.append(ABORTED_TEXT)
                    self._sink.progress_update.emit(device, ABORTED_TEXT + "\n")
                    success = False
                    break
                try:
                    output, cmd_success = self._run_step(cmd, device, ssh_steps, sftp_worker, local_worker,
                                                         timeout, overall)
                except Exception as error:  # noqa: BLE001 - веб: шаг с ошибкой не стирает прежний вывод
                    if not self._web_output:
                        raise
                    output, cmd_success = f"Ошибка выполнения: {error}", False

                if output:
                    if output_all:
                        output_all.append("\n")
                    output_all.append(output)
                success = success and cmd_success
                if not success:
                    logger.info("[%s] Остановка выполнения из-за ошибки в команде", device.host)
                    break

            return output_all.text(), success

        except Exception as error:  # noqa: BLE001 - итог хоста с текстом ошибки
            message = f"Ошибка: {error}"
            logger.info(message)
            self._sink.progress_update.emit(device, message)
            return message, False

        finally:
            ssh_steps.close()
            with self._executor_lock:
                self._active_executors.difference_update((ssh_worker, sftp_worker, local_worker))
                self._active_ssh_workers.pop(device.iid, None)

    def send_input(self, device_iid: str, text: str) -> bool:
        """Отправить ввод в активную SSH-сессию хоста; False, если её нет."""
        with self._executor_lock:
            worker = self._active_ssh_workers.get(device_iid)
        if worker is None:
            return False
        worker.send_input(text)
        return True

    def abort(self) -> None:
        self._abort_event.set()
        with self._executor_lock:
            futures = tuple(self._futures)
            for executor in self._active_executors:
                try:
                    executor.abort()
                except Exception as error:  # noqa: BLE001
                    logger.debug("CommandRun: ошибка прерывания исполнителя: %s", error)
            self._active_executors.clear()
            self._active_ssh_workers.clear()
        for future in futures:
            future.cancel()
        logger.info("CommandRun: флаг прерывания установлен")
