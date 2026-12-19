"""Удалённая установка мастера: подготовка, SSH, пакеты, Veyon, VNC на отмеченных хостах.

У каждого хоста одно подключение SSH, выбранные установщики идут по порядку.
С подготовкой сервисы хоста идут двумя группами: «prepare» под учётными данными входа
для подготовки, остальные - новым подключением под учётными данными для подготовленных хостов.
Каждая выбранная ячейка (хост, сервис) получает ровно один итог, включая отказ
при подключении и операции, не начатые из-за отмены. Ход установки передаётся
обратными вызовами (ядро публикует их событиями).
"""

from __future__ import annotations

import logging
import shlex
import threading
from core.context import CtxThread, CtxTimer
from concurrent.futures import ThreadPoolExecutor, as_completed
from dataclasses import dataclass, replace
from importlib import import_module
from types import SimpleNamespace
from typing import Any, Callable

from core.commands.executor_base import CredentialsResult, get_credentials
from core.setup.types import (
    INSTALLERS,
    RESULT_ABORT,
    RESULT_ERROR,
    RESULT_IGNORE,
    RESULT_SUCCESS,
)
from core.services.pools import TrackedThreadPoolExecutor

log = logging.getLogger(__name__)


@dataclass(frozen=True)
class InstallHost:
    """Хост плана установки (поля, которые читают установщики)."""

    iid: str
    name: str
    host: str
    port: int | None = None
    vnc_port: int | None = None
    credential_iid: str | None = None
    use_sudo: bool | None = None
    node_iid: str | None = None


class RemoteServiceInstaller:
    """Установка выбранных сервисов на хосты плана; run() блокирует до конца."""

    def __init__(
        self,
        devices: list[InstallHost],
        services: dict[str, bool],
        *,
        on_result: Callable[[InstallHost, str, int, str], None],
        on_log: Callable[[str, str, str], None],
        on_error: Callable[[str], None],
        ssh_public_key: str = "",
        veyon_public_key_pem: str = "",
        veyon_key_name: str = "",
        veyon_access_group: str | None = None,
        vnc_password: str = "",
        vnc_port: int = 5900,
        veyon_server_port: int = 11100,
        vnc_server: str = "kmsvnc",
        vnc_password_login: bool = True,
        extra_packages: list[str] | None = None,
        default_credential_iid: str = "",
        ssh_private_key_path: str = "",
        credential_items: tuple = (),
        veyon_private_key: str = "",
        ssh_settings: dict[str, Any] | None = None,
        service_options: tuple = (),
        prepare: Any = None,
        agent: Any = None,
        thread_count: int = 8,
    ) -> None:
        self.devices = list(devices)
        self.services = dict(services)
        # План агента хоста (AgentPlan) или None.
        self.agent = agent if self.services.get("agent") else None
        self.installers = tuple(INSTALLERS)
        self.service_order = tuple(item.key for item in self.installers)
        if set(self.services) - set(self.service_order):
            raise ValueError("Неизвестный сервис установки")
        # PreparePlan: подготовка выполняется под своими учётными данными, остальные
        # сервисы хоста - под учётными данными для подготовленных хостов.
        self.prepare = prepare if self.services.get("prepare") else None
        if self.services.get("prepare") and self.prepare is None:
            raise ValueError("Не заданы параметры подготовки")
        self._on_result = on_result
        self._on_log = on_log
        self._on_error = on_error
        # iid -> "prepare" | "after": стадия учётных данных хоста.
        self._stages: dict[str, str] = {}
        # (iid, service) -> итоговый код.
        self._codes: dict[tuple[str, str], int] = {}
        option_values = dict(service_options)
        self.service_options = tuple(
            (item.key, item.build_parameters(dict(option_values.get(item.key, ()))))
            for item in self.installers if self.services.get(item.key) and item.parameters
        )
        self.ssh_public_key = ssh_public_key or ""
        self.veyon_public_key_pem = veyon_public_key_pem or ""
        self.veyon_key_name = veyon_key_name or ""
        self.veyon_access_group = veyon_access_group
        self.vnc_password = vnc_password or ""
        self.vnc_port = vnc_port
        self.veyon_server_port = veyon_server_port
        # Выбранный сервер VNC: ровно он ставится на шаге «vnc».
        self.vnc_server = vnc_server
        self.vnc_password_login = bool(vnc_password_login)
        self.extra_packages = list(extra_packages or [])
        # Учётные данные по умолчанию мастера (могли ещё не быть сохранены); "" - нет.
        self.default_credential_iid = default_credential_iid or ""
        self.ssh_private_key_path = ssh_private_key_path
        # Учётные данные плана: (iid, логин, пароль) с паролями, введёнными в мастере.
        self.credential_items = tuple(credential_items)
        self.veyon_private_key = veyon_private_key
        defaults = {"port": 22, "connect_timeout": 5, "ssh_connect_timeout": 10}
        self._ssh_settings = SimpleNamespace(**{**defaults, **dict(ssh_settings or {})})
        self._thread_count = max(1, int(thread_count))
        self._result_lock = threading.Lock()
        self._terminal_results: set[tuple[str, str]] = set()
        self._connections: set[Any] = set()
        self._connecting: set[Any] = set()
        self._local_abort = threading.Event()

    # --- Общее ---------------------------------------------------------------

    @property
    def aborted(self) -> bool:
        return self._local_abort.is_set()

    def run(self) -> None:
        """Установка целиком; незакрытые ячейки получают итог в конце."""
        try:
            self._execute_install()
        except Exception:
            log.exception("Удалённая установка: сбой оркестрации")
            self._on_error("Не удалось завершить установку. Подробности в журнале.")
        finally:
            aborted = self._local_abort.is_set()
            for device in self.devices:
                for service in self.service_order:
                    if self.services.get(service):
                        self._report(device, service, RESULT_ABORT if aborted else RESULT_ERROR,
                                     "Прервано" if aborted else "Операция не завершилась успешно")

    def report_all(self, service: str, code: int, output: str) -> None:
        """Итог сервиса на всех хостах (отказ подготовки на машине оператора)."""
        for device in self.devices:
            self._report(device, service, code, output)

    def _report(self, device: InstallHost, service: str, code: int, output: str) -> None:
        key = (device.iid, service)
        with self._result_lock:
            if key in self._terminal_results:
                return
            self._terminal_results.add(key)
            self._codes[key] = code
        self._on_result(device, service, code, output)

    def _log(self, host: str, service: str, message: str) -> None:
        self._on_log(host, service, message)

    def _execute_install(self) -> None:
        log.info("Удалённая установка: %d хостов, сервисы %s", len(self.devices),
                 [k for k, v in self.services.items() if v])
        with TrackedThreadPoolExecutor(max_workers=self._thread_count, thread_name_prefix="setup-install",
                                       label="Установка сервисов", ephemeral=True) as pool:
            futures = {}
            for device in self.devices:
                if self._local_abort.is_set():
                    break
                futures[pool.submit(self._run_for_device, device, metadata={
                    "type": "service_install", "host": device.host, "device": device.name})] = device
            for future in as_completed(futures):
                device = futures[future]
                try:
                    future.result()
                except Exception as error:  # noqa: BLE001 - итог хоста закроет run()
                    message = f"Error on {device.host}: {error}"
                    log.error(message)
                    self._on_error(message)
        log.info("Удалённая установка: завершена")

    def _run_for_device(self, device: InstallHost) -> None:
        if not self._local_abort.is_set():
            self._install_on_host(device)

    def abort(self) -> None:
        if self._local_abort.is_set():
            return
        self._local_abort.set()
        with self._result_lock:
            transports = tuple(self._connections)
            clients = tuple(self._connecting)

        def close_connections() -> None:
            for transport in transports:
                try:
                    transport.cancel()
                except Exception:  # noqa: BLE001
                    log.warning("Не удалось отменить операцию установки")
            for ssh in clients:
                try:
                    ssh.close()
                except Exception:  # noqa: BLE001
                    log.warning("Не удалось закрыть подключение установки")

        # Закрытие paramiko может ждать блокировку транспорта: не в вызывающем потоке.
        CtxThread(target=close_connections, daemon=True, name="setup-abort").start()
        log.info("Удалённая установка: запрошена отмена")

    # --- Учётные данные -------------------------------------------------------

    def _credential(self, iid: str | None) -> tuple[str, str] | None:
        """(логин, пароль) учётных данных из плана мастера."""
        if not iid:
            return None
        for credential_iid, login, password in self.credential_items:
            if credential_iid == iid:
                return login, password
        return None

    def _global_credential_iid(self) -> str:
        """Учётные данные по умолчанию, выбранные в мастере."""
        return self.default_credential_iid

    def _stage(self, device: InstallHost) -> str | None:
        """Стадия учётных данных хоста: None - подготовка не выбрана."""
        if self.prepare is None:
            return None
        return self._stages.get(device.iid, "prepare")

    def _resolve_credentials(self, device: InstallHost, stage: str | None = None) -> CredentialsResult:
        """Учётные данные плана и выбранный ключ.

        С подготовкой: стадия "prepare" - учётные данные входа для подготовки, "after" -
        учётные данные для подготовленных хостов; у обеих выбранный ключ и пароль,
        если есть (как у обычного входа); по умолчанию - стадия хоста.
        """
        stage = stage or self._stage(device)
        key = get_credentials(device, key_path=self.ssh_private_key_path or None).private_key
        if stage is not None:
            if stage == "prepare":
                # Пустой вход - учётные данные хоста (колонка шага «Хосты»), иначе по умолчанию.
                iid = self.prepare.connect_credential_iid
                chosen = self._credential(iid) if iid else (
                    self._credential(device.credential_iid) or self._credential(self._global_credential_iid())
                )
                if chosen is None:
                    raise ValueError(
                        "Учётные данные входа для подготовки не найдены" if iid
                        else "У хоста нет своих учётных данных, а учётные данные по умолчанию не заданы"
                    )
            else:
                # Пустой iid - учётные данные по умолчанию; свои учётные данные хоста не учитываются:
                # после подготовки запись хоста её теряет.
                chosen = self._credential(self.prepare.after_credential_iid or self._global_credential_iid())
                if chosen is None:
                    raise ValueError("Учётные данные для подготовленных хостов не найдены")
            return CredentialsResult(username=chosen[0] or "root", password=chosen[1] or None, private_key=key)
        known = {iid: (login, password) for iid, login, password in self.credential_items}
        chosen = known.get(device.credential_iid) if device.credential_iid else None
        if chosen is None and self.default_credential_iid:
            chosen = known.get(self.default_credential_iid)
            if chosen is None:
                raise ValueError("Учётные данные не найдены в плане")
        return CredentialsResult(
            username=(chosen[0] or "root") if chosen else "root",
            password=(chosen[1] or None) if chosen else None,
            private_key=key,
        )

    def _resolve_use_sudo(self, device: InstallHost) -> bool:
        """sudo при входе не под root (root отсекает вызывающий по логину).

        Исключение хоста (``use_sudo=False``) соблюдается везде, кроме стадии
        подготовки: заводская учётка входа - администратор, без sudo подготовка
        невозможна.
        """
        if self.prepare is not None and self._stage(device) != "after":
            return True
        return device.use_sudo is not False

    # --- Хост ----------------------------------------------------------------

    def _report_selected(self, device: InstallHost, code: int, message: str) -> None:
        for service in self.service_order:
            if self.services.get(service):
                self._report(device, service, code, message)

    def _install_on_host(self, device: InstallHost) -> None:
        from core.setup.context import OperationContext
        from core.setup.types import validate_port

        operation_context = OperationContext.from_worker(self)
        section = "SSH"
        try:
            validate_port(device.port or self._ssh_settings.port)
            if self.services.get("vnc"):
                section = "VNC"
                validate_port(device.vnc_port or self.vnc_port)
            for descriptor in self.installers:
                if self.services.get(descriptor.key):
                    section = descriptor.label
                    descriptor.validate(operation_context.parameters)
        except (ValueError, TypeError) as error:
            reason = str(error) if isinstance(error, ValueError) else "Неверный тип параметра"
            self._report_selected(device, RESULT_ERROR, f"Установка не начата. {section}: {reason}")
            return
        if self._local_abort.is_set():
            self._report_selected(device, RESULT_ABORT, "Прервано")
            return
        if not device.host:
            self._report_selected(device, RESULT_ERROR, "Не указан host")
            return
        if device.node_iid and device.node_iid != "local":
            self._report_selected(device, RESULT_ERROR, "Установка доступна только локальным хостам")
            return

        selected = tuple(d for d in self.installers if self.services.get(d.key))
        if self.prepare is not None:
            groups = (tuple(d for d in selected if d.key == "prepare"),
                      tuple(d for d in selected if d.key != "prepare"))
        else:
            groups = (selected,)
        for index, group in enumerate(groups):
            if not group or self._local_abort.is_set():
                continue
            if index:
                code = self._codes.get((device.iid, "prepare"))
                if code not in (RESULT_SUCCESS, RESULT_IGNORE):
                    for descriptor in group:
                        self._report(device, descriptor.key, RESULT_ERROR, "Пропущено: подготовка хоста не выполнена")
                    return
                # Остальные сервисы - новое подключение под учётными данными для подготовленных хостов.
                self._stages[device.iid] = "after"
            # Неудача группы подготовки не выходит из цикла: следующая группа
            # получит «Пропущено» с причиной, а не общий итог «не завершилась».
            self._run_installers(device, group, operation_context)

    def _run_installers(self, device: InstallHost, descriptors: tuple, operation_context: Any) -> bool:
        """Одно подключение SSH и установщики группы; False - не подключились.

        Ошибки подключения и предварительной проверки получают только ячейки
        этой группы: ячейки следующих групп закрывает вызывающий.
        """
        import paramiko

        services = tuple(descriptor.key for descriptor in descriptors)
        stage = self._stage(device)
        try:
            creds = self._resolve_credentials(device)
        except Exception as error:  # noqa: BLE001
            # Текст ValueError составлен для пользователя (каких учётных данных нет).
            message = str(error) if isinstance(error, ValueError) and str(error) else \
                "Не удалось найти выбранные учётные данные"
            for service in services:
                self._report(device, service, RESULT_ERROR, message)
            return False
        port = device.port or self._ssh_settings.port
        use_sudo = self._resolve_use_sudo(device)
        # sudo от root бессмысленен (пароль sudo ушёл бы первой строкой stdin команды).
        if creds.username == "root":
            use_sudo = False
        sudo_password = creds.password if use_sudo else None
        # Сведения о подключении страница собирает по сервису "ssh".
        log_service = "ssh"
        if creds.username != "root":
            if use_sudo:
                self._log(device.host, log_service, f"sudo включён (non-root логин: {creds.username})")
            else:
                self._log(device.host, log_service, f"sudo выключен у хоста (логин: {creds.username})")

        ssh = None
        timer = None
        connected = False
        try:
            ssh = paramiko.SSHClient()
            with self._result_lock:
                self._connecting.add(ssh)
            timer = CtxTimer(max(1, self._ssh_settings.connect_timeout), ssh.close)
            timer.daemon = True
            timer.start()
            ssh.set_missing_host_key_policy(paramiko.AutoAddPolicy())
            if self._local_abort.is_set():
                raise InterruptedError("Setup cancelled")
            ssh.connect(
                hostname=device.host,
                username=creds.username,
                password=creds.password,
                pkey=creds.private_key,
                port=port,
                timeout=self._ssh_settings.connect_timeout,
                banner_timeout=self._ssh_settings.connect_timeout,
                auth_timeout=self._ssh_settings.ssh_connect_timeout,
            )
            connected = True
        except Exception as error:  # noqa: BLE001
            message = f"SSH connection failed: {error}"
            if stage is not None:
                # Логин и способ входа: иначе не понять, какие учётные данные не подошли.
                how = " и ".join(
                    part for part, present in (("ключом", creds.private_key is not None),
                                               ("паролем", bool(creds.password))) if present
                ) or "ключами ~/.ssh и агента"
                when = "для подготовки" if stage == "prepare" else "после подготовки"
                message = (f"Не удалось подключиться {when} под «{creds.username}» "
                           f"({how}): {type(error).__name__}: {error}")
            for service in services:
                self._log(device.host, service, "Ошибка SSH-подключения")
                self._report(device, service, RESULT_ABORT if self._local_abort.is_set() else RESULT_ERROR, message)
            return False
        finally:
            if timer is not None:
                timer.cancel()
            with self._result_lock:
                self._connecting.discard(ssh)
            if not connected and ssh is not None:
                ssh.close()

        from core.setup.transport import SetupTransport

        transport = SetupTransport(ssh, self._local_abort, use_sudo, sudo_password)
        user_transport = SetupTransport(ssh, self._local_abort)
        with self._result_lock:
            self._connections.update((transport, user_transport))
        run_cmd, write_file = transport.run, transport.write_file

        def sftp_append(remote_rel_path: str, content: str) -> tuple[bool, str]:
            from core.setup.templates import AUTHORIZED_KEYS_SCRIPT

            code, out, error = user_transport.run("python3 -c " + shlex.quote(AUTHORIZED_KEYS_SCRIPT),
                                                  stdin_data=content)
            return out == "PRESENT", error if code else ""

        try:
            code, platform, error = run_cmd(
                "uname -s; test -d /run/systemd/system && command -v systemctl; command -v dnf || command -v apt-get",
                timeout=10,
            )
            sudo_problem = {
                # Транспорт: sudo спросил пароль, а в учётных данных его нет.
                "PermissionError": (f"sudo на хосте требует пароль, а в учётных данных «{creds.username}» "
                                    "его нет: укажите пароль в учётных данных или настройте NOPASSWD"),
                # Вход мог пройти по ключу, поэтому неверный пароль обнаруживается только здесь.
                "SudoPasswordRejected": (f"sudo на хосте отклонил пароль учётных данных «{creds.username}»: "
                                         "укажите в учётных данных пароль этой учётной записи на хосте"),
            }.get(error) if code != 0 else None
            if sudo_problem:
                for service in services:
                    self._report(device, service, RESULT_ERROR, sudo_problem)
                return False
            if code != 0 and self._local_abort.is_set():
                # Отмена закрыла канал проверки: это «Отмена», а не отказ хоста.
                for service in services:
                    self._report(device, service, RESULT_ABORT, "Прервано")
                return False
            if code != 0:
                detail = error.splitlines()[-1] if error else f"код {code}"
                for service in services:
                    self._report(device, service, RESULT_ERROR, f"Не удалось проверить систему хоста: {detail}")
                return False
            if not platform.startswith("Linux\n") or "systemctl" not in platform:
                for service in services:
                    self._report(device, service, RESULT_ERROR, "Нужен Linux с systemd и dnf/apt-get")
                return False
            for descriptor in descriptors:
                if self._local_abort.is_set():
                    return False
                if (device.iid, descriptor.key) in self._terminal_results:
                    continue
                module, name = descriptor.implementation.split(":")
                try:
                    context = replace(operation_context, options=dict(self.service_options).get(descriptor.key, ()))
                    installer = getattr(import_module(module), name)(context)
                    installer.install(device, ssh, run_cmd, write_file, sftp_append)
                except Exception as error:  # noqa: BLE001
                    # Тип ошибки - в ячейку, подробности - в журнал.
                    log.exception("Удалённая установка: установщик %s не выполнен", descriptor.key)
                    self._report(device, descriptor.key, RESULT_ERROR,
                                 "Не удалось выполнить установщик сервиса: " + type(error).__name__)
            return True
        finally:
            with self._result_lock:
                self._connections.discard(transport)
                self._connections.discard(user_transport)
            try:
                ssh.close()
            except Exception:  # noqa: BLE001
                pass
