"""Настройка Veyon оператора (окно «Настройки Veyon»): ключи, WebAPI, служба, диагностика.

Чтение - veyon-cli без прав. Запись (config set, authkeys, service) - через запрос
авторизации (`core.elevation`): повышенный процесс в Windows не отдаёт вывод, поэтому
каждая операция проверяет итог фактическим состоянием (перечитыванием конфигурации,
наличием файла ключа, состоянием и PID службы, реестром автозапуска).

Каждая операция возвращает `Outcome`: успех и текст ошибки для окна.
"""

from __future__ import annotations

import locale
import logging
import os
import re
import shlex
import subprocess
import sys
import time
from typing import Any

import requests

from core import session_user
from core.elevation import is_running_elevated, run_elevated
from core.outcome import Outcome
from core.session_user import SessionUser
from core.veyon.service import CLI_ENV, VeyonService, _decode, keys_root, veyon_env

log = logging.getLogger(__name__)

KEY_TYPES = ("private", "public")
_KEY_NAME = re.compile(r"[A-Za-z0-9_][A-Za-z0-9_.\-]{0,127}")
_PERMISSION_MARKERS = (
    "недоступна для записи", "not writable", "permission denied", "доступа для записи", "access denied",
    "access is denied", "operation not permitted", "requires root", "requires administrator",
)


def is_permission_error(text: str) -> bool:
    lowered = (text or "").lower()
    return any(marker in lowered for marker in _PERMISSION_MARKERS)


def normalize_group_name(group: str) -> str:
    """Имя группы без домена и BUILTIN, в нижнем регистре: «BUILTIN\\Пользователи» = «Пользователи»."""
    return group.replace("BUILTIN\\", "").rsplit("\\", 1)[-1].strip().lower()


class VeyonAdmin:
    def __init__(self, service: VeyonService) -> None:
        self._service = service

    # --- Запуск veyon-cli ------------------------------------------------------

    def _fake_cli(self) -> bool:
        """Свой veyon-cli (тесты): состояние службы, PID и автозапуск - от него."""
        return bool(os.environ.get(CLI_ENV))

    def _run(self, args: list[str], timeout: float = 15) -> subprocess.CompletedProcess:
        command = self._service.cli_console() + args
        kwargs: dict[str, Any] = {"capture_output": True, "timeout": timeout, "env": veyon_env(headless=True)}
        if sys.platform == "win32":
            kwargs["creationflags"] = subprocess.CREATE_NO_WINDOW
        try:
            result = subprocess.run(command, **kwargs)
        except FileNotFoundError:
            return subprocess.CompletedProcess(command, -1, "", "veyon-cli not found")
        except Exception as error:  # noqa: BLE001
            return subprocess.CompletedProcess(command, -1, "", str(error))
        return subprocess.CompletedProcess(command, result.returncode, _decode(result.stdout), _decode(result.stderr))

    def _ok(self, result: subprocess.CompletedProcess) -> bool:
        return self._service.cli_succeeded(result.returncode, result.stderr or "")

    def _run_write(self, args: list[str], timeout: float = 120.0) -> subprocess.CompletedProcess:
        """Запись: без прав - через запрос авторизации (итог проверяет вызывающий)."""
        command = self._service.cli_console() + args
        if is_running_elevated():
            return self._run(args, timeout)
        ok, err = run_elevated(command, timeout=timeout, env=veyon_env(headless=True))
        return subprocess.CompletedProcess(command, 0 if ok else -1, "", "" if ok else err)

    def _run_shell_write(self, script: str, timeout: float = 120.0) -> tuple[bool, str]:
        if sys.platform == "win32":
            command = [os.environ.get("ComSpec", "cmd.exe"), "/s", "/c", script]
        else:
            command = ["bash", "-c", script]
        return run_elevated(command, timeout=timeout, env=veyon_env(headless=True))

    @staticmethod
    def key_file_exists(name: str, key_type: str) -> bool:
        return os.path.isfile(os.path.join(keys_root(), key_type, name, "key"))

    @staticmethod
    def _detail(result: subprocess.CompletedProcess) -> str:
        return f"stderr: {result.stderr or ''}, stdout: {result.stdout or ''}"

    # --- Ключи -----------------------------------------------------------------

    def list_auth_keys(self) -> list[str]:
        """Имена ключей без повтора private/public."""
        result = self._run(["authkeys", "list"])
        if not self._ok(result):
            log.error("Veyon: список ключей не получен. %s", self._detail(result))
            return []
        names = {line.strip().split("/")[0] for line in (result.stdout or "").splitlines() if "/" in line}
        return sorted(name for name in names if name)

    def list_auth_keys_detailed(self) -> list[dict[str, str]]:
        """[{name, type, pair_id, group}] из таблицы `authkeys list details`."""
        result = self._run(["authkeys", "list", "details"])
        if not self._ok(result):
            return []
        keys = []
        for line in (result.stdout or "").splitlines():
            line = line.strip()
            if not line.startswith("|") or "ИМЯ" in line or "NAME" in line or "---" in line or "─" in line:
                continue
            parts = [part.strip() for part in line.split("|") if part.strip()]
            if len(parts) >= 2:
                keys.append({"name": parts[0], "type": parts[1], "pair_id": parts[2] if len(parts) > 2 else "",
                             "group": parts[3] if len(parts) > 3 else ""})
        # Открытый ключ берёт ИД пары у закрытого: veyon-cli без прав не читает файл.
        # Группа не заимствуется: «???» или пусто - ключ закрыт группой, в которую
        # текущий пользователь не входит, это состояние скрывать нельзя.
        private = {k["name"]: k["pair_id"] for k in keys if k["type"] == "private"}
        for key in keys:
            if key["type"] == "public" and key["pair_id"] in ("???", "", None):
                key["pair_id"] = private.get(key["name"], "")
        return keys

    def create_auth_key(self, name: str) -> Outcome:
        if not name:
            return Outcome(False, "Не задано имя ключа")
        result = self._run_write(["authkeys", "create", name])
        if self._ok(result) and self.key_file_exists(name, "private"):
            return Outcome(True)
        return Outcome(False, f"Создание ключа {name} не удалось. {self._detail(result)}")

    def delete_auth_key_single(self, name: str, key_type: str) -> Outcome:
        if not name or key_type not in KEY_TYPES:
            return Outcome(False, "Неверное имя или тип ключа")
        result = self._run_write(["authkeys", "delete", f"{name}/{key_type}"])
        if self._ok(result) and not self.key_file_exists(name, key_type):
            return Outcome(True)
        return Outcome(False, f"Удаление ключа {name}/{key_type} не удалось. {self._detail(result)}")

    def export_auth_key(self, name: str, key_type: str, file_path: str, owner: SessionUser | None = None) -> Outcome:
        if key_type not in KEY_TYPES:
            return Outcome(False, "Неверный тип ключа")
        export_args = ["authkeys", "export", f"{name}/{key_type}", file_path]
        if sys.platform != "win32" and not is_running_elevated() and not os.environ.get("DNO_NO_ELEVATION"):
            # Ядро пользователя: файл создаёт повышенный процесс (root), он же возвращает его пользователю.
            script = (shlex.join(self._service.cli_console() + export_args)
                      + f" && chown {os.getuid()}:{os.getgid()} {shlex.quote(file_path)}")
            ok, err = self._run_shell_write(script)
            result = subprocess.CompletedProcess(export_args, 0 if ok else -1, "", "" if ok else err)
        else:
            result = self._run_write(export_args)
        if not self._ok(result):
            return Outcome(False, f"Экспорт ключа {name}/{key_type} не удался. {self._detail(result)}")
        if not os.path.isfile(file_path):
            return Outcome(False, f"Экспорт ключа {name}/{key_type} завершился без ошибки, но файл {file_path} "
                                  f"не создан. stdout: {result.stdout or ''}")
        if os.path.getsize(file_path) == 0:
            return Outcome(False, f"Файл ключа {file_path} пустой после экспорта {name}/{key_type}. "
                                  f"stdout: {result.stdout or ''}")
        self._fix_export_ownership(file_path, owner)
        return Outcome(True)

    @staticmethod
    def _fix_export_ownership(file_path: str, owner: SessionUser | None = None) -> None:
        """Ядро от root: файл экспорта (его создал veyon-cli) отдаётся пользователю сеанса."""
        user = owner or session_user.from_environment()
        if user is None or sys.platform == "win32":
            return
        try:
            os.chown(file_path, user.uid, user.gid)
        except OSError:
            pass

    def import_auth_key(self, name: str, key_type: str, file_path: str) -> Outcome:
        if key_type not in KEY_TYPES:
            return Outcome(False, "Неверный тип ключа")
        result = self._run_write(["authkeys", "import", f"{name}/{key_type}", file_path])
        if self._ok(result) and self.key_file_exists(name, key_type):
            return Outcome(True)
        return Outcome(False, f"Импорт ключа {name}/{key_type} не удался. {self._detail(result)}")

    def extract_public_key(self, name: str) -> Outcome:
        result = self._run_write(["authkeys", "extract", name])
        if self._ok(result) and self.key_file_exists(name, "public"):
            return Outcome(True)
        return Outcome(False, f"Извлечение публичного ключа из {name} не удалось. {self._detail(result)}")

    def set_key_access_group(self, name: str, key_type: str, group: str) -> Outcome:
        """Группа доступа ключа; группа проверяется до запроса авторизации.

        Veyon в Windows делает группу владельцем файла ключа («группа:R +
        Администраторы:F»): если текущий пользователь в неё не входит, ключ становится
        нечитаем и перечитанная группа пуста - это ожидаемый итог, а не ошибка.
        """
        group = (group or "").strip()
        if not group:
            return Outcome(False, "Имя группы доступа не задано")
        if not self.group_exists(group):
            return Outcome(False, f"Группа '{group}' не найдена на этом компьютере. Проверьте имя группы "
                                  "(например, «Пользователи» или «Администраторы»).")
        result = self._run_write(["authkeys", "setaccessgroup", f"{name}/{key_type}", group])
        if not self._ok(result):
            return Outcome(False, f"Изменение группы доступа для {name}/{key_type} не удалось. "
                                  f"{self._detail(result)}")
        actual = next((k.get("group", "") for k in self.list_auth_keys_detailed()
                       if k.get("name") == name and k.get("type") == key_type), "")
        if actual and actual != "???" and normalize_group_name(actual) != normalize_group_name(group):
            return Outcome(False, f"Изменение группы доступа для {name}/{key_type} не подтвердилось: "
                                  f"фактическая группа '{actual}', ожидалась '{group}'.")
        return Outcome(True)

    @staticmethod
    def group_exists(group: str) -> bool:
        if sys.platform == "win32":
            import ctypes
            from ctypes import wintypes

            sid = ctypes.create_string_buffer(68)
            sid_size = wintypes.DWORD(68)
            domain = ctypes.create_unicode_buffer(256)
            domain_size = wintypes.DWORD(256)
            use = wintypes.DWORD()
            return bool(ctypes.windll.advapi32.LookupAccountNameW(
                None, group.replace("BUILTIN\\", ""), sid, ctypes.byref(sid_size), domain,
                ctypes.byref(domain_size), ctypes.byref(use)))
        try:
            return subprocess.run(["getent", "group", group], capture_output=True, timeout=5,
                                  env=veyon_env()).returncode == 0
        except Exception:  # noqa: BLE001 - getent недоступен: операцию не блокировать
            return True

    @staticmethod
    def _run_capture(args: list[str], timeout: int = 10) -> str | None:
        """stdout консольной утилиты; в Windows - в кодировке OEM (cp866 для ru-RU)."""
        try:
            kwargs: dict[str, Any] = {"capture_output": True, "timeout": timeout}
            if sys.platform == "win32":
                kwargs["creationflags"] = subprocess.CREATE_NO_WINDOW
            out = subprocess.run(args, **kwargs).stdout
        except Exception:  # noqa: BLE001
            return None
        if sys.platform == "win32":
            try:
                import ctypes

                encoding = f"cp{ctypes.windll.kernel32.GetOEMCP()}"
            except Exception:  # noqa: BLE001
                encoding = "cp866"
        else:
            encoding = locale.getpreferredencoding(False) or "utf-8"
        return out.decode(encoding, errors="replace") if isinstance(out, bytes) else (out or "")

    def list_user_groups(self, include_domain: bool = False) -> list[str]:
        """Группы пользователей: `net localgroup` (+ `net group /domain`) или `getent group`."""
        groups: list[str] = []
        if sys.platform == "win32":
            commands = [(["net", "localgroup"], 10)]
            if include_domain:
                commands.append((["net", "group", "/domain"], 20))
            for command, timeout in commands:
                out = self._run_capture(command, timeout) or ""
                groups += [line.strip()[1:].strip() for line in out.splitlines() if line.strip().startswith("*")]
        else:
            out = self._run_capture(["getent", "group"])
            if out:
                groups = [line.split(":", 1)[0] for line in out.splitlines() if line.strip()]
            else:
                try:
                    with open("/etc/group", encoding="utf-8", errors="replace") as file:
                        groups = [line.split(":", 1)[0] for line in file if line.strip()]
                except OSError:
                    groups = []
        unique = list(dict.fromkeys(g for g in groups if g))
        unique.sort(key=str.lower)
        return unique

    # --- Конфигурация Veyon ---------------------------------------------------

    def _config_get(self, key: str) -> str:
        return (self._run(["config", "get", key]).stdout or "").strip()

    def get_webapi_enabled(self) -> bool:
        return "true" in self._config_get("WebAPI/HttpServerEnabled").lower()

    def get_webapi_port(self) -> int:
        for line in (self._run(["config", "list"]).stdout or "").splitlines():
            line = line.strip()
            if line.startswith("WebAPI/HttpServerPort="):
                try:
                    return int(line.split("=")[1])
                except (ValueError, IndexError):
                    return 11080
        return 11080

    def get_webapi_connection_limit(self) -> int:
        try:
            value = int(self._config_get("WebAPI/ConnectionLimit"))
            return value if value > 0 else 32
        except ValueError:
            return 32

    def get_auth_method(self) -> int | None:
        """0 - без проверки, 1 - по ключу, 2 - по паролю."""
        try:
            return int(self._config_get("Authentication/Method"))
        except ValueError:
            return None

    def _config_set(self, key: str, value: str, check, label: str) -> Outcome:
        result = self._run_write(["config", "set", key, value])
        if self._ok(result) and check():
            return Outcome(True)
        return Outcome(False, f"{label} не удалось. stderr: {result.stderr or ''}")

    def set_webapi_enabled(self, enabled: bool) -> Outcome:
        return self._config_set("WebAPI/HttpServerEnabled", "true" if enabled else "false",
                                lambda: self.get_webapi_enabled() == enabled, "Изменение состояния WebAPI")

    def set_webapi_port(self, port: int) -> Outcome:
        return self._config_set("WebAPI/HttpServerPort", str(port), lambda: self.get_webapi_port() == port,
                                "Изменение порта WebAPI")

    def set_webapi_connection_limit(self, limit: int) -> Outcome:
        return self._config_set("WebAPI/ConnectionLimit", str(int(limit)),
                                lambda: self.get_webapi_connection_limit() == int(limit),
                                "Изменение лимита соединений WebAPI")

    def set_auth_method_key_file(self) -> Outcome:
        return self._config_set("Authentication/Method", "1", lambda: self.get_auth_method() == 1,
                                "Включение аутентификации по ключу")

    # --- Служба Veyon ---------------------------------------------------------

    def _status(self) -> str:
        self._service.invalidate_installed_cache()
        return self._service.get_service_status()

    def service_pid(self) -> int | None:
        if self._fake_cli():
            out = (self._run(["service", "pid"]).stdout or "").strip()
            return int(out) if out.isdigit() else None
        try:
            import psutil
        except ImportError:
            return None
        name = "veyon-service.exe" if sys.platform == "win32" else "veyon-service"
        try:
            for process in psutil.process_iter(["name"]):
                if (process.info["name"] or "").lower() == name:
                    return process.pid
        except psutil.Error:
            pass
        return None

    def _systemctl(self, action: str, timeout: float = 60.0) -> tuple[bool, str]:
        return run_elevated(["systemctl", action, "veyon"], timeout=timeout, env=veyon_env(headless=False))

    def _start_stop(self, action: str, wanted: str, label: str) -> Outcome:
        result = self._run_write(["service", action], timeout=60)
        if not self._ok(result) and not self._fake_cli():
            # Запасной путь: net start/stop или systemctl.
            if sys.platform == "win32":
                run_elevated(["net", action, "VeyonService"], timeout=60)
            else:
                self._systemctl(action)
        time.sleep(1)
        if self._status() == wanted:
            return Outcome(True)
        return Outcome(False, result.stderr or f"{label} Veyon Service не удался")

    def start_service(self) -> Outcome:
        return self._start_stop("start", "running", "Запуск")

    def stop_service(self) -> Outcome:
        return self._start_stop("stop", "stopped", "Остановка")

    def restart_service(self, poll_timeout: float = 25.0) -> Outcome:
        """Успех - служба запущена и PID процесса сменился (защита от тихого отказа без прав)."""
        old_pid = self.service_pid()
        elevation_err = ""
        if self._fake_cli() or is_running_elevated():
            result = self._run(["service", "restart"], 60)
            if not self._ok(result) and not self._fake_cli():
                if sys.platform == "win32":
                    self.stop_service()
                    time.sleep(2)
                    self.start_service()
                else:
                    self._systemctl("restart", 20)
        else:
            # «&», а не «&&»: net start выполняется и при остановленной службе.
            command = (["cmd", "/c", "net stop VeyonService & net start VeyonService"]
                       if sys.platform == "win32" else ["systemctl", "restart", "veyon"])
            ok, err = run_elevated(command, timeout=60)
            if not ok:
                # Код net.exe не решает: итог определяет проверка состояния ниже.
                elevation_err = err or "Операция отклонена или не выполнена"
        deadline = time.monotonic() + poll_timeout
        new_pid = None
        status = ""
        while time.monotonic() < deadline:
            time.sleep(0.5 if self._fake_cli() else 2)
            status = self._status()
            new_pid = self.service_pid()
            if status == "running":
                break
        if self._status() != "running":
            return Outcome(False, elevation_err or "Сервис не запущен после перезапуска")
        if old_pid is not None and new_pid == old_pid:
            return Outcome(False, elevation_err or "Перезапуск не выполнен - процесс сервиса не изменился "
                                                   "(недостаточно прав?)")
        return Outcome(True)

    @staticmethod
    def _windows_start_mode() -> str:
        """auto, manual, disabled или unknown - из реестра (вывод sc qc переведён)."""
        try:
            import winreg

            with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, r"SYSTEM\CurrentControlSet\Services\VeyonService", 0,
                                winreg.KEY_READ) as key:
                start, _ = winreg.QueryValueEx(key, "Start")
                return {2: "auto", 3: "manual", 4: "disabled"}.get(int(start), "unknown")
        except Exception:  # noqa: BLE001
            return "unknown"

    def _set_windows_start_mode(self, mode: str) -> Outcome:
        """`sc config VeyonService start= ...`: veyon-cli service register не меняет режим у установленной службы."""
        value = {"auto": "auto", "manual": "demand", "disabled": "disabled"}.get(mode)
        if value is None:
            return Outcome(False, f"Неизвестный режим автозапуска: {mode}")
        ok, err = run_elevated(["sc", "config", "VeyonService", "start=", value], timeout=30)
        actual = self._windows_start_mode()
        if ok and actual == mode:
            return Outcome(True)
        if ok:
            return Outcome(False, f"Режим автозапуска не применён (требуется {mode}, фактически {actual})")
        return Outcome(False, err or "Операция отклонена или не выполнена")

    def register_service(self) -> Outcome:
        if sys.platform == "win32" and not self._fake_cli():
            if self._windows_start_mode() == "unknown":
                self._run_write(["service", "register"], timeout=60)
                if self._windows_start_mode() == "unknown":
                    return Outcome(False, "Сервис Veyon не установлен - veyon-cli service register не смог его "
                                          "зарегистрировать")
            return self._set_windows_start_mode("auto")
        result = self._run_write(["service", "register"])
        if self._ok(result):
            return Outcome(True)
        if self._fake_cli():
            return Outcome(False, result.stderr or "Регистрация не удалась")
        self._systemctl("enable")
        try:
            enabled = subprocess.run(["systemctl", "is-enabled", "veyon"], capture_output=True, timeout=5,
                                     env=veyon_env()).returncode == 0
        except Exception:  # noqa: BLE001
            enabled = False
        return Outcome(enabled, "" if enabled else "Не удалось включить автозапуск")

    def unregister_service(self) -> Outcome:
        """Windows: только ручной запуск (`sc config ... demand`); veyon-cli service unregister удалил бы службу."""
        if sys.platform == "win32" and not self._fake_cli():
            mode = self._windows_start_mode()
            if mode == "unknown":
                return Outcome(False, "Сервис VeyonService не найден")
            if mode == "disabled":
                return Outcome(True)
            return self._set_windows_start_mode("manual")
        result = self._run_write(["service", "unregister"])
        if self._ok(result):
            return Outcome(True)
        if self._fake_cli():
            return Outcome(False, result.stderr or "Отмена автозапуска не удалась")
        self._systemctl("disable")
        try:
            disabled = subprocess.run(["systemctl", "is-enabled", "veyon"], capture_output=True, timeout=5,
                                      env=veyon_env()).returncode != 0
        except Exception:  # noqa: BLE001
            disabled = False
        return Outcome(disabled, "" if disabled else "Не удалось отменить автозапуск")

    # --- Сводка для окна и диагностика ----------------------------------------

    def snapshot(self) -> dict[str, Any]:
        """Данные окна: ключи, WebAPI, служба, метод входа (как загрузка окна)."""
        cli = self._service.is_cli_available()
        data: dict[str, Any] = {"cli": cli}
        if not cli:
            return data
        loaders = {
            "keys_detailed": (self.list_auth_keys_detailed, []),
            "keys": (self.list_auth_keys, []),
            "webapi_enabled": (self.get_webapi_enabled, False),
            "port": (self.get_webapi_port, 11080),
            "conn_limit": (self.get_webapi_connection_limit, 32),
            "service_status": (self._service.get_service_status, "unknown"),
            "auth_method": (self.get_auth_method, None),
        }
        for key, (loader, fallback) in loaders.items():
            try:
                data[key] = loader()
            except Exception:  # noqa: BLE001
                data[key] = fallback
        return data

    def diagnostics(self, webapi_url: str, port: str, key_name: str) -> list[dict[str, Any]]:
        """Строки проверки: veyon-cli, ключ, WebAPI, служба (ok, подпись, текст)."""
        lines: list[dict[str, Any]] = []
        cli = self._service.cli_gui()[-1]
        if os.path.isfile(cli):
            lines.append({"ok": True, "label": "veyon-cli", "text": f"найден - {cli}"})
        else:
            lines.append({"ok": False, "label": "veyon-cli", "text": "не найден в PATH и стандартных директориях"})
        if key_name:
            key_file = self._service.find_key_file(key_name)
            lines.append({"ok": bool(key_file), "label": "Ключ",
                          "text": f"найден - {key_file}" if key_file else f"'{key_name}' не найден"})
        else:
            lines.append({"ok": False, "label": "Ключ", "text": "не выбран"})
        url = webapi_url or self._service.endpoint().url
        try:
            session = requests.Session()
            session.trust_env = False
            response = session.get(url + "hoststate/localhost", timeout=3)
            if response.status_code == 200:
                lines.append({"ok": True, "label": "WebAPI", "text": f"доступен (порт {port})"})
            else:
                lines.append({"ok": False, "label": "WebAPI", "text": f"отвечает код {response.status_code}"})
        except Exception:  # noqa: BLE001
            lines.append({"ok": False, "label": "WebAPI",
                          "text": "не доступен - проверьте, запущен ли Veyon Service"})
        status = self._status()
        texts = {"running": (True, "запущен"), "stopped": (False, "остановлен")}
        ok, text = texts.get(status, (False, "статус неизвестен"))
        lines.append({"ok": ok, "label": "Сервис", "text": text})
        return lines
