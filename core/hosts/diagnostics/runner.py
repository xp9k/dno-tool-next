"""Параллельная диагностика хостов: скользящее окно задач и один SSH-сеанс на хост.

Сетевые ресурсы принадлежат запуску и закрываются при отмене. Итоги - колбэки
(вызываются из рабочих потоков): результат проверки, сообщение журнала, ошибка
запуска, ход (завершено, выполняется, ожидает) и завершение после drain задач.
"""

from __future__ import annotations

import threading
import time
from concurrent.futures import FIRST_COMPLETED, ThreadPoolExecutor, wait
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Callable
from uuid import uuid4

from core.commands.device import Device
from core.context import CtxTimer
from core.commands.executor_base import get_credentials, key_lookup_options
from core.hosts.diagnostics.checks import ACTIVE_MAP, check_rfb_banner, run_ssh_cmd, tcp_probe, vnc_auth_check
from core.hosts.diagnostics.state import CHECKS, CheckResult, CheckState, OperationControl
from core.services.pools import TrackedThreadPoolExecutor

# Ключи иконок результатов
ICON_OK = "result_success"
ICON_ERR = "result_failure"
ICON_WARN = "result_warning"
ICON_ABORT = "result_cancelled"
ICON_PENDING = "result_pending"

# Способ SSH-авторизации: код -> подпись для журнала и подсказки.
_AUTH_METHOD_LABEL = {
    "key": "ключ",
    "password": "пароль",
    "unknown": "способ не уточнён",
}


@dataclass
class DiagnosticsDevice:
    """Хост проверки: поля хоста и устройство для учётных данных."""

    iid: str
    name: str
    host: str
    port: int | None = None
    vnc_port: int | None = None
    device: Device = field(default=None, repr=False)  # type: ignore[assignment]

    @classmethod
    def from_host(cls, data: dict[str, Any]) -> "DiagnosticsDevice":
        device = Device.from_host(data)
        vnc_port = data.get("vnc_port")
        vnc_port = vnc_port if type(vnc_port) is int and 1 <= vnc_port <= 65535 else None
        return cls(device.iid, device.name, device.host, device.port, vnc_port, device)


@dataclass
class RunnerSettings:
    vnc_password: str = ""
    veyon_server_port: int = 11100
    vnc_port: int = 5900
    ssh_port: int = 22
    connect_timeout: float = 5
    auth_timeout: float = 10
    window: int = 8


class DiagnosticsRunner:
    def __init__(
        self,
        devices: list[DiagnosticsDevice],
        components: list[str],
        settings: RunnerSettings,
        veyon_key: Callable[[], str | None],
        on_result: Callable[[CheckResult], None],
        on_message: Callable[[str, str, str], None],
        on_error: Callable[[str], None],
        on_progress: Callable[[int, int, int], None],
        on_finished: Callable[[], None],
        run_id: str = "",
    ) -> None:
        self.devices = list(devices)
        self.components = [c for c in components if c in ("ssh", "veyon", "vnc")]
        self.settings = settings
        self.vnc_password = settings.vnc_password or ""
        self.veyon_server_port = settings.veyon_server_port or 11100
        self.vnc_port = settings.vnc_port or 5900
        self.ssh_port = settings.ssh_port or 22
        self._veyon_key = veyon_key
        self._on_result = on_result
        self._on_message = on_message
        self._on_error = on_error
        self._on_progress = on_progress
        self._on_finished = on_finished
        self.run_id = run_id or uuid4().hex
        self.control = OperationControl()
        self._local_abort = self.control.cancelled
        self._pool: ThreadPoolExecutor | None = None
        self._pool_lock = threading.RLock()
        self._results_lock = threading.RLock()
        self._results: dict[tuple[str, str], CheckResult] = {}
        self._timing = threading.local()
        self.failed = False

    # ------------------------------------------------------------ запуск

    def run(self) -> None:
        """Скользящее окно задач с обязательным drain перед завершением."""
        pending: dict[Any, DiagnosticsDevice] = {}
        remaining = iter(self.devices)
        exhausted = False
        completed = 0
        try:
            with self._pool_lock:
                if self._local_abort.is_set():
                    return
                window = max(1, min(16, int(self.settings.window or 1)))
                self._pool = TrackedThreadPoolExecutor(max_workers=window, thread_name_prefix="diagnostics",
                                                       label="Диагностика", ephemeral=True)
            while pending or not exhausted:
                while not exhausted and not self._local_abort.is_set() and len(pending) < window:
                    device = next(remaining, None)
                    if device is None:
                        exhausted = True
                        break
                    try:
                        with self._pool_lock:
                            if self._local_abort.is_set():
                                break
                            future = self._pool.submit(self._run_owned, device, metadata={
                                "type": "diagnostics", "host": device.host, "device": device.name})
                        pending[future] = device
                    except RuntimeError:
                        self.failed = True
                        self._complete_missing(device, CheckState.UNAVAILABLE,
                                               "Пул перегружен или остановлен; повторите проверку")
                        completed += 1
                active = sum(future.running() for future in pending)
                self._on_progress(completed, active, max(0, len(self.devices) - completed - active))
                if self._local_abort.is_set():
                    exhausted = True
                if not pending:
                    continue
                done, _ = wait(pending, timeout=0.1, return_when=FIRST_COMPLETED)
                for future in done:
                    device = pending.pop(future)
                    if not future.cancelled():
                        try:
                            future.result()
                        except Exception:  # noqa: BLE001 - проверка хоста не роняет запуск
                            self.failed = True
                            self._complete_missing(device, CheckState.UNAVAILABLE,
                                                   "Ошибка выполнения проверки; повторите запуск")
                    completed += 1
        except Exception as error:  # noqa: BLE001 - причина уходит в журнал окна
            self.failed = True
            self._on_error(f"Не удалось запустить диагностику: {type(error).__name__}")
        finally:
            try:
                if self._pool is not None:
                    self._pool.shutdown(wait=True, cancel_futures=True)
            finally:
                state = CheckState.CANCELLED if self._local_abort.is_set() else CheckState.UNAVAILABLE
                reason = ("Отменено пользователем" if self._local_abort.is_set()
                          else "Проверка не выполнена из-за ошибки запуска")
                for device in self.devices:
                    self._complete_missing(device, state, reason)
                self._on_progress(completed, 0, 0)
                self._on_finished()

    def abort(self) -> None:
        """Отменить свою очередь и закрыть активные сетевые ресурсы."""
        self.control.abort()
        with self._pool_lock:
            if self._pool is not None:
                self._pool.shutdown(wait=False, cancel_futures=True)

    @staticmethod
    def _identity(device: DiagnosticsDevice) -> str:
        return device.iid or device.host

    def _complete_missing(self, device: DiagnosticsDevice, state: CheckState, reason: str) -> None:
        for component in self.components:
            for key in CHECKS[component]:
                with self._results_lock:
                    previous = self._results.get((self._identity(device), key))
                if previous is None or previous.state in (CheckState.PENDING, CheckState.RUNNING):
                    self._emit(device, key, "result_cancelled" if state == CheckState.CANCELLED else "result_skip",
                               state.value, reason, state)

    def _run_owned(self, device: DiagnosticsDevice) -> None:
        if self._local_abort.is_set():
            return
        self._timing.services = None
        self._timing.vnc_server = None
        try:
            self._run_for_device(device)
        finally:
            self._complete_missing(
                device,
                CheckState.CANCELLED if self._local_abort.is_set() else CheckState.UNAVAILABLE,
                "Отменено" if self._local_abort.is_set() else "Зависимый этап недоступен",
            )

    def _perform(self, device: DiagnosticsDevice, keys: tuple[str, ...], operation: Callable[[], None]) -> None:
        if self._local_abort.is_set():
            return
        self._timing.start = time.monotonic()
        for key in keys:
            self._emit(device, key, "result_executing", "Выполняется", "Проверка выполняется", CheckState.RUNNING)
        operation()

    def _port_ok(self, device: DiagnosticsDevice, key: str) -> bool:
        with self._results_lock:
            result = self._results.get((self._identity(device), key))
        return result is not None and result.state == CheckState.SUCCESS

    # ------------------------------------------------------------ хост

    def _run_for_device(self, device: DiagnosticsDevice) -> None:
        """Независимые сетевые проверки и один SSH-сеанс на хост."""
        host = device.host
        if "ssh" in self.components:
            self._perform(device, ("ssh.port", "ssh.ping"), lambda: self._check_ssh_port(device, host))
        if "veyon" in self.components:
            self._perform(device, ("veyon.server_port",), lambda: self._check_veyon_server_port(device, host))
            if self._port_ok(device, "veyon.server_port"):
                self._perform(device, ("veyon.handshake",), lambda: self._check_veyon_handshake(device, host))
        if "vnc" in self.components:
            self._perform(device, ("vnc.port",), lambda: self._check_vnc_port(device, host))
            if self._port_ok(device, "vnc.port"):
                self._perform(device, ("vnc.rfb",), lambda: self._check_vnc_rfb(device, host))
                if self._port_ok(device, "vnc.rfb"):
                    self._perform(device, ("vnc.auth",), lambda: self._check_vnc_auth(device, host))
        if self._local_abort.is_set():
            return
        if "ssh" in self.components and not self._port_ok(device, "ssh.port"):
            self._complete_missing(device, CheckState.UNAVAILABLE, "Не удалось проверить: SSH-порт недоступен")
            return
        ssh = self._open_ssh(device, host, emit_auth="ssh" in self.components)
        if ssh is None:
            self._complete_missing(
                device, CheckState.UNAVAILABLE,
                "Не удалось проверить: нет SSH-соединения; проверьте учётную запись, ключ и доступность порта")
            return
        try:
            if "ssh" in self.components:
                self._perform(device, ("ssh.echo",), lambda: self._check_ssh_echo(device, host, ssh))
                self._perform(device, ("ssh.sudo",), lambda: self._check_ssh_sudo(device, host, ssh))
            if "veyon" in self.components:
                self._perform(device, ("veyon.service", "veyon.autostart"),
                              lambda: self._service(device, ssh, "veyon", "veyon.service", "veyon.autostart"))
            if "vnc" in self.components:
                self._perform(device, ("vnc.backend",), lambda: self._check_vnc_backend(device, host, ssh))
                server = self._timing.vnc_server
                if server is None:
                    reason = "Не удалось проверить: VNC-сервер на хосте не определён"
                    for key in ("vnc.activity", "vnc.autostart"):
                        self._emit(device, key, "result_skip", CheckState.UNAVAILABLE.value, reason,
                                   CheckState.UNAVAILABLE)
                elif server == "krfb":
                    self._perform(device, ("vnc.activity", "vnc.autostart"),
                                  lambda: self._check_krfb_autostart(device, host, ssh))
                else:
                    self._perform(device, ("vnc.activity", "vnc.autostart"),
                                  lambda: self._service(device, ssh, server, "vnc.activity", "vnc.autostart"))
        finally:
            self.control.remove(ssh.close)
            ssh.close()

    def _emit(self, device: DiagnosticsDevice, check_key: str, icon: str, text: str, detail: str,
              state: CheckState | None = None) -> None:
        """Состояние хранится отдельно от оформления и привязано к запуску."""
        if state is None:
            state = {
                ICON_ERR: CheckState.ERROR,
                ICON_WARN: CheckState.WARNING,
                "result_skip": CheckState.SKIPPED,
                "result_cancelled": CheckState.CANCELLED,
            }.get(icon, CheckState.SUCCESS)
        if self._local_abort.is_set():
            if state == CheckState.RUNNING:
                return
            state, icon, text, detail = CheckState.CANCELLED, "result_cancelled", "Отменено", "Отменено пользователем"
        result = CheckResult(self.run_id, device, check_key, state, icon, text, detail,
                             max(0, time.monotonic() - getattr(self._timing, "start", time.monotonic())), time.time())
        with self._results_lock:
            self._results[(self._identity(device), check_key)] = result
        self._on_result(result)

    def _service(self, device: DiagnosticsDevice, ssh, service: str, activity_key: str, autostart_key: str) -> None:
        snapshot = getattr(self._timing, "services", None)
        if snapshot is None:
            code, out = run_ssh_cmd(
                ssh,
                'for s in veyon x11vnc kmsvnc; do a=$(systemctl is-active $s); ar=$?; e=$(systemctl is-enabled $s); '
                'er=$?; printf \'DNO|%s|active|%s|%s\\nDNO|%s|enabled|%s|%s\\n\' "$s" "$ar" "$a" "$s" "$er" "$e"; done',
            )
            records = {}
            for line in out.splitlines():
                parts = line.split("|")
                if len(parts) == 5 and parts[0] == "DNO":
                    records[(parts[1], parts[2])] = (parts[3], parts[4])
            snapshot = (code, records)
            self._timing.services = snapshot
        code, records = snapshot
        for key, kind, expected in ((activity_key, "active", "active"), (autostart_key, "enabled", "enabled")):
            status = records.get((service, kind))
            if code != 0 or not status:
                self._emit(device, key, "result_skip", "Не удалось проверить",
                           "systemctl: ошибка выполнения или доступа", CheckState.UNAVAILABLE)
            elif status == ("0", expected):
                self._emit(device, key, ICON_OK, "Активен" if kind == "active" else "Включён",
                           f"{service}: {kind}={expected}")
            elif status[1] in ("inactive", "disabled", "static", "indirect", "masked", "not-found", "failed",
                               "enabled-runtime"):
                self._emit(device, key, ICON_ERR if status[1] == "failed" else ICON_WARN,
                           ACTIVE_MAP.get(status[1], status[1]),
                           f"{service}: {kind}={status[1]}; проверьте настройку службы")
            else:
                self._emit(device, key, "result_skip", "Неизвестно", f"{service}: {kind}: неподтверждённый ответ",
                           CheckState.UNAVAILABLE)

    def _open_ssh(self, device: DiagnosticsDevice, host: str, emit_auth: bool = True):
        """SSH-соединение хоста или None; при выбранном SSH итог входа - проверка ssh.auth."""
        import paramiko

        self._timing.start = time.monotonic()
        if emit_auth:
            self._emit(device, "ssh.auth", "result_executing", "Подключение", "Подключение SSH", CheckState.RUNNING)
        port_ssh = device.port or self.ssh_port
        try:
            creds = get_credentials(device.device)
            ssh = paramiko.SSHClient()
            self.control.add(ssh.close)
            timer = CtxTimer(20.0, ssh.close)
            timer.daemon = True
            timer.start()
            ssh.set_missing_host_key_policy(paramiko.AutoAddPolicy())
            started = time.monotonic()
            ssh.connect(
                hostname=host,
                username=creds.username,
                password=creds.password,
                pkey=creds.private_key,
                port=port_ssh,
                timeout=self.settings.connect_timeout,
                banner_timeout=self.settings.connect_timeout,
                auth_timeout=self.settings.auth_timeout,
                **key_lookup_options(),
            )
            timer.cancel()
            latency = (time.monotonic() - started) * 1000.0
            method_code = self._detect_auth_method(ssh, creds)
            method_label = _AUTH_METHOD_LABEL.get(method_code, _AUTH_METHOD_LABEL["unknown"])
            if emit_auth:
                auth_icon = {"key": "key_exists", "password": "veyon_login"}.get(method_code, ICON_OK)
                self._emit(
                    device, "ssh.auth", auth_icon, method_label.capitalize(),
                    f"SSH-подключение успешно: {creds.username}@{host}:{port_ssh}, "
                    f"авторизация: {method_label}, задержка {latency:.0f} мс")
            self._on_message(host, "ssh", f"подключено ({method_label}, {latency:.0f} мс)")
            return ssh
        except Exception as error:  # noqa: BLE001 - причина входа показывается в ячейке
            if "timer" in locals():
                timer.cancel()
            if "ssh" in locals():
                self.control.remove(ssh.close)
                ssh.close()
            import socket

            if isinstance(error, paramiko.AuthenticationException):
                reason = "Отказ авторизации"
            elif isinstance(error, (TimeoutError, socket.timeout)):
                reason = "Таймаут SSH"
            elif isinstance(error, paramiko.ssh_exception.NoValidConnectionsError):
                reason = "SSH-порт недоступен"
            elif isinstance(error, socket.gaierror):
                reason = "Ошибка разрешения имени"
            else:
                reason = "Ошибка протокола SSH"
            if emit_auth:
                self._emit(device, "ssh.auth", ICON_ERR, reason,
                           f"{reason}: {host}:{port_ssh} ({type(error).__name__})")
            self._on_message(host, "ssh", reason)
            return None

    @staticmethod
    def _detect_auth_method(ssh, creds) -> str:
        """Сработавший способ входа: key, password или unknown."""
        try:
            transport = ssh.get_transport() if hasattr(ssh, "get_transport") else None
            handler = getattr(transport, "auth_handler", None) if transport is not None else None
            raw = getattr(handler, "auth_method", None) if handler is not None else None
            mapping = {"publickey": "key", "password": "password", "keyboard-interactive": "password"}
            if raw and raw in mapping:
                return mapping[raw]
        except Exception:  # noqa: BLE001 - тогда по учётным данным
            pass
        has_key = creds.private_key is not None
        has_pwd = bool(getattr(creds, "password", None))
        if has_key and has_pwd:
            return "unknown"
        if has_key:
            return "key"
        if has_pwd:
            return "password"
        return "unknown"

    # --- SSH ---

    def _check_ssh_port(self, device: DiagnosticsDevice, host: str) -> None:
        """Одно TCP-подключение: задержка (колонка «Пинг») и состояние порта."""
        port = device.port or self.ssh_port
        ok, latency, reason = tcp_probe(host, port, timeout=2.0, control=self.control)
        if ok:
            self._emit(device, "ssh.ping", ICON_OK, f"{latency:.0f} мс", f"Задержка {latency:.0f} мс")
            self._emit(device, "ssh.port", ICON_OK, "Открыт", f"SSH-порт {port} открыт")
        else:
            self._emit(device, "ssh.ping", ICON_ERR, reason, f"SSH-порт недоступен: {reason}")
            self._emit(device, "ssh.port", ICON_ERR, reason, f"SSH-порт {port} недоступен: {reason}")

    def _check_ssh_echo(self, device: DiagnosticsDevice, host: str, ssh) -> None:
        code, out = run_ssh_cmd(ssh, "echo OK", timeout=10)
        if code == 0 and out == "OK":
            self._emit(device, "ssh.echo", ICON_OK, "OK",
                       f"Команда `echo OK` выполнена успешно (exit=0, stdout={out!r})")
        else:
            self._emit(device, "ssh.echo", ICON_ERR, f"Ошибка (код {code})",
                       f"Команда `echo OK`: exit={code}, stdout={out!r}")

    def _check_ssh_sudo(self, device: DiagnosticsDevice, host: str, ssh) -> None:
        code, out = run_ssh_cmd(ssh, "id -u", timeout=10)
        if code != 0:
            self._emit(device, "ssh.sudo", "result_skip", "Не удалось проверить", f"id -u: код {code}; {out}",
                       CheckState.UNAVAILABLE)
            return
        if out.strip() == "0":
            self._emit(device, "ssh.sudo", ICON_OK, "Root", "Пользователь - root (id -u == 0)")
            return
        # sudo без пароля (NOPASSWD)
        if self._local_abort.is_set():
            return
        code2, out2 = run_ssh_cmd(ssh, "sudo -n true", timeout=10)
        if code2 == 0:
            self._emit(device, "ssh.sudo", ICON_OK, "NOPASSWD", "Пользователь не root, но sudo без пароля работает")
            return
        # sudo с паролем учётных данных через sudo -S
        from core.commands.sudo_utils import should_use_sudo

        creds = get_credentials(device.device)
        if self._local_abort.is_set():
            return
        if creds.password:
            # sudo -S -p '': пароль из stdin, пустое приглашение не путает вывод
            code3, out3 = run_ssh_cmd(ssh, "sudo -S -p '' true", timeout=10, stdin_data=creds.password + "\n")
            if code3 == 0:
                hint = ("Sudo с паролем работает, но у хоста отмечено «Не повышать права "
                        "через sudo»: команды выполняются без повышения прав.")
                if should_use_sudo(device.device, creds.username):
                    hint = "Sudo с паролем работает. Пароль будет подан автоматически."
                self._emit(device, "ssh.sudo", ICON_WARN, "Пароль", hint)
                return
        err = f"код {code3}: {out3}" if creds.password else f"код {code2}: {out2}"
        self._emit(device, "ssh.sudo", ICON_ERR, "Нет sudo", f"Пользователь не root и sudo недоступно: {err}")

    # --- Veyon ---

    def _check_veyon_server_port(self, device: DiagnosticsDevice, host: str) -> None:
        port = self.veyon_server_port
        ok, latency, reason = tcp_probe(host, port, timeout=2.0, control=self.control)
        if ok:
            self._emit(device, "veyon.server_port", ICON_OK, f"Открыт ({latency:.0f} мс)",
                       f"Veyon-порт {host}:{port} - открыт, задержка {latency:.0f} мс")
        else:
            self._emit(device, "veyon.server_port", ICON_ERR, reason, f"Veyon-порт {host}:{port} - {reason}")

    def _check_veyon_handshake(self, device: DiagnosticsDevice, host: str) -> None:
        """Рукопожатие Veyon с отменой запуска и общим сроком."""
        from core.veyon.rfb_bridge import VeyonRFBHandshake

        handshake = None
        timer = None
        try:
            key_file = self._veyon_key()
            if not key_file:
                self._emit(device, "veyon.handshake", "result_skip", "Нет локального ключа",
                           "Настройте ключ Veyon и включите RFB bridge", CheckState.UNAVAILABLE)
                return
            path = Path(key_file)
            handshake = VeyonRFBHandshake(host=host, port=self.veyon_server_port, key_data=path.read_text(),
                                          key_name=path.parent.name, connect_timeout=5, access_control_timeout=60)
            self.control.add(handshake.cancel)
            timer = CtxTimer(70, handshake.cancel)
            timer.daemon = True
            timer.start()
            if self._local_abort.is_set():
                return
            sock, _ = handshake.connect()
            sock.close()
            self._emit(device, "veyon.handshake", ICON_OK, "OK", "Veyon: авторизация и access-control пройдены")
        except Exception as error:  # noqa: BLE001 - тип ошибки в подробностях
            self._emit(device, "veyon.handshake", ICON_ERR, "Ошибка handshake",
                       f"Veyon: {type(error).__name__}; проверьте ключ, права доступа и подтверждение на хосте")
        finally:
            if timer:
                timer.cancel()
            if handshake:
                self.control.remove(handshake.cancel)
                handshake.cancel()

    # --- VNC ---

    def _vnc_port_for_device(self, device: DiagnosticsDevice) -> int:
        return int(device.vnc_port or self.vnc_port)

    def _check_vnc_port(self, device: DiagnosticsDevice, host: str) -> None:
        port = self._vnc_port_for_device(device)
        ok, latency, reason = tcp_probe(host, port, timeout=2.0, control=self.control)
        if ok:
            self._emit(device, "vnc.port", ICON_OK, f"Открыт ({latency:.0f} мс)",
                       f"Порт VNC {host}:{port} - открыт, задержка {latency:.0f} мс")
        else:
            self._emit(device, "vnc.port", ICON_ERR, reason, f"Порт VNC {host}:{port} - {reason}")

    def _check_vnc_rfb(self, device: DiagnosticsDevice, host: str) -> None:
        port = self._vnc_port_for_device(device)
        ok, banner = check_rfb_banner(host, port, timeout=5.0, control=self.control)
        if ok:
            self._emit(device, "vnc.rfb", ICON_OK, banner, f"RFB-баннер: {banner}")
        else:
            self._emit(device, "vnc.rfb", ICON_ERR, banner, f"Чтение RFB-баннера с {host}:{port}: {banner}")

    def _check_vnc_auth(self, device: DiagnosticsDevice, host: str) -> None:
        port = self._vnc_port_for_device(device)
        icon, text = vnc_auth_check(host, port, self.vnc_password, control=self.control)
        self._emit(device, "vnc.auth", icon, text, f"VNC Auth (security type 2) для {host}:{port}: {text}")

    def _check_vnc_backend(self, device: DiagnosticsDevice, host: str, ssh) -> None:
        """Какой VNC-сервер стоит на хосте (kmsvnc, x11vnc, KRFB).

        Сервер определяется на самом хосте, сохранённый выбор не участвует: по
        найденному серверу идут проверки «Работа» и «Авто». Признак - работающая
        служба или процесс, затем включённый автозапуск, затем установленная
        программа (мастер прежний пакет не удаляет, а только останавливает).
        Программа KRFB есть в МОС всегда, поэтому сама по себе признаком не считается.
        """
        code, out = run_ssh_cmd(
            ssh,
            "x11=0; krfb=0; kms=0; x11bin=0; kms_bin=0; x11en=0; kmsen=0; krfben=0; "
            # kmsvnc: системная служба или процесс.
            "systemctl is-active kmsvnc >/dev/null 2>&1 && kms=1; "
            "pgrep -x kmsvnc >/dev/null 2>&1 && kms=1; "
            "systemctl is-enabled kmsvnc >/dev/null 2>&1 && kmsen=1; "
            "command -v kmsvnc >/dev/null 2>&1 && kms_bin=1; "
            # x11vnc: служба активна или процесс жив.
            "systemctl is-active x11vnc >/dev/null 2>&1 && x11=1; "
            "pgrep -x x11vnc >/dev/null 2>&1 && x11=1; "
            "systemctl is-enabled x11vnc >/dev/null 2>&1 && x11en=1; "
            "command -v x11vnc >/dev/null 2>&1 && x11bin=1; "
            # krfb: служба мастера включена для всех или у пользователя.
            '[ "$(systemctl --global is-enabled krfb-dno.service 2>/dev/null)" = enabled ] && krfben=1; '
            "ls /home/*/.config/systemd/user/*.wants/krfb-dno.service >/dev/null 2>&1 && krfben=1; "
            # krfb: пользовательская служба krfb-dno/krfb активна или процесс жив.
            "XU=$(loginctl list-sessions --no-legend 2>/dev/null "
            "| awk '$4==\"seat0\" {print $3; exit}'); "
            'if [ -n "$XU" ]; then '
            "XUID=$(id -u $XU 2>/dev/null); "
            # Смена пользователя без PAM (setpriv; гостевой сеанс ломает runuser).
            "ASU=$(command -v setpriv >/dev/null 2>&1 && echo S || echo R); "
            'asuser() { if [ "$ASU" = S ]; then '
            "setpriv --reuid=$XUID --regid=$(id -g $XU) --init-groups "
            "env XDG_RUNTIME_DIR=/run/user/$XUID "
            'DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/$XUID/bus "$@"; '
            "else "
            "runuser -u $XU -- env XDG_RUNTIME_DIR=/run/user/$XUID "
            'DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/$XUID/bus "$@"; '
            "fi; }; "
            'if [ "$(id -un)" = "$XU" ]; then '
            "systemctl --user is-active app-org.kde.krfb.service >/dev/null 2>&1 && krfb=1; "
            "systemctl --user is-active krfb-dno.service >/dev/null 2>&1 && krfb=1; "
            "systemctl --user is-active krfb.service >/dev/null 2>&1 && krfb=1; "
            "else "
            "asuser systemctl --user is-active app-org.kde.krfb.service >/dev/null 2>&1 && krfb=1; "
            "asuser systemctl --user is-active krfb-dno.service >/dev/null 2>&1 && krfb=1; "
            "asuser systemctl --user is-active krfb.service >/dev/null 2>&1 && krfb=1; "
            "fi; fi; "
            "pgrep -x krfb >/dev/null 2>&1 && krfb=1; "
            'echo "V:$kms:$x11:$krfb:$kmsen:$x11en:$krfben:$kms_bin:$x11bin"',
            timeout=15,
        )
        if code != 0 or "V:" not in (out or ""):
            self._emit(device, "vnc.backend", ICON_ERR, "ошибка",
                       f"Не удалось определить VNC-сервер: код {code}; проверьте права SSH")
            return
        try:
            part = (out or "").split("V:")[-1].strip()
            vals = part.split(":")[:8]
            if len(vals) != 8 or any(v not in ("0", "1") for v in vals):
                raise ValueError("Некорректные флаги")
            flags = [v == "1" for v in vals]
        except Exception:  # noqa: BLE001 - неверный ответ хоста
            self._emit(device, "vnc.backend", ICON_ERR, "ошибка", "Некорректный формат ответа определения VNC-сервера")
            return
        names = ("kmsvnc", "x11vnc", "krfb")
        running = [name for name, on in zip(names, flags[0:3]) if on]
        enabled = [name for name, on in zip(names, flags[3:6]) if on]
        installed = [name for name, on in zip(names[:2], flags[6:8]) if on]
        if len(running) > 1:
            self._timing.vnc_server = running[0]
            icon, text = ICON_WARN, " + ".join(running)
            detail = ("Работают несколько VNC-серверов: " + ", ".join(running) + ". "
                      "Проверьте слушающие сокеты через ss -ltnp; повторная установка через "
                      "мастер остановит лишний сервер.")
        elif running:
            self._timing.vnc_server = running[0]
            icon, text = ICON_OK, running[0]
            detail = f"Работает {running[0]}"
        elif enabled or installed:
            found = enabled or installed
            self._timing.vnc_server = found[0]
            icon, text = ICON_WARN, f"{found[0]} (не зап.)"
            detail = (f"{'Автозапуск включён' if enabled else 'Установлен'}: {', '.join(found)}, но сервер не работает. "
                      "x11vnc и kmsvnc - системные службы, KRFB требует сеанс "
                      "пользователя (без входа не стартует).")
        else:
            icon, text = ICON_ERR, "не найден"
            detail = ("VNC-сервер не установлен. Установите его через мастер "
                      "настройки (шаг «Установка» - сервис VNC).")
        self._emit(device, "vnc.backend", icon, text, detail)

    def _check_krfb_autostart(self, device: DiagnosticsDevice, host: str, ssh) -> None:
        """Активность и автозапуск отдельно для каждой пользовательской службы krfb."""
        script = (
            "XU=$(loginctl list-sessions --no-legend 2>/dev/null | awk '$4==\"seat0\" {print $3; exit}'); "
            'if [ -z "$XU" ]; then echo no-x-session; exit 0; fi; '
            'XUID=$(id -u "$XU"); XHOME=$(getent passwd "$XU" | cut -d: -f6); '
            'asuser() { if [ "$(id -u)" = "$XUID" ]; then '
            'env XDG_RUNTIME_DIR=/run/user/$XUID DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/$XUID/bus "$@"; '
            "elif command -v setpriv >/dev/null 2>&1; then "
            'setpriv --reuid=$XUID --regid=$(id -g "$XU") --init-groups env XDG_RUNTIME_DIR=/run/user/$XUID '
            'DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/$XUID/bus "$@"; '
            'else runuser -u "$XU" -- env XDG_RUNTIME_DIR=/run/user/$XUID '
            'DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/$XUID/bus "$@"; fi; }; '
            "for u in app-org.kde.krfb.service krfb-dno.service krfb.service; do "
            'a=$(asuser systemctl --user is-active "$u"); ar=$?; '
            'e=$(asuser systemctl --user is-enabled "$u"); er=$?; '
            'printf "DNO|%s|%s|%s|%s|%s\\n" "$u" "$ar" "$a" "$er" "$e"; done; '
            "pgrep -x krfb >/dev/null && echo DNO-PROCESS; "
            'for f in "$XHOME/.config/autostart/krfb.desktop" "$XHOME/.config/autostart/org.kde.krfb.desktop" '
            "/etc/xdg/autostart/org.kde.krfb.desktop; do "
            'if [ -f "$f" ]; then echo DNO-DESKTOP-UNCERTAIN; fi; done; true'
        )
        code, out = run_ssh_cmd(ssh, script, timeout=15)
        if code != 0 or "no-x-session" in out:
            reason = ("Нет пользовательской сессии" if "no-x-session" in out
                      else "Ошибка выполнения или доступа к user systemd")
            for key in ("vnc.activity", "vnc.autostart"):
                self._emit(device, key, "result_skip", reason, reason, CheckState.UNAVAILABLE)
            return
        records = []
        for line in out.splitlines():
            parts = line.split("|")
            if len(parts) == 6 and parts[0] == "DNO":
                records.append(parts)
        active = any(p[2:4] == ["0", "active"] for p in records)
        enabled = any(p[4:6] == ["0", "enabled"] for p in records)
        process = "DNO-PROCESS" in out
        access_denied = any(marker in out.casefold() for marker in (
            "permission denied", "access denied", "operation not permitted", "отказано в доступе"))
        no_bus = "failed to connect to bus" in out.casefold()
        valid = len(records) == 3 and all(
            p[3] in ("active", "inactive", "failed", "unknown")
            and p[5] in ("enabled", "disabled", "static", "indirect", "masked", "not-found", "enabled-runtime")
            for p in records
        )
        if not valid and not active:
            self._emit(device, "vnc.activity", "result_skip",
                       "Отказ доступа" if access_denied else "Нет пользовательской шины" if no_bus
                       else "Ошибка выполнения",
                       "Не удалось достоверно прочитать user units; проверьте доступ к пользовательской шине и права SSH",
                       CheckState.UNAVAILABLE)
        else:
            self._emit(device, "vnc.activity", ICON_OK if active or process else ICON_WARN,
                       "Активен" if active or process else "Неактивен",
                       "krfb: user unit или процесс" if active or process else "krfb: все проверенные юниты неактивны")
        if enabled:
            self._emit(device, "vnc.autostart", ICON_OK, "Включён", "krfb: найден enabled user unit")
        elif "DNO-DESKTOP-UNCERTAIN" in out or not valid:
            self._emit(device, "vnc.autostart", "result_skip", "Не подтверждён",
                       "Проверьте desktop-автозапуск krfb, Hidden, OnlyShowIn и пользовательские переопределения",
                       CheckState.UNAVAILABLE)
        else:
            self._emit(device, "vnc.autostart", ICON_WARN, "Не включён",
                       "User units не enabled; наличие процесса не подтверждает автозапуск")
