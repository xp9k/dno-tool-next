"""Veyon на машине оператора: veyon-cli, состояние службы, миниатюры и функции.

Способ связи с хостами - `veyon.transport`:

- `native` (по умолчанию): ядро говорит с Veyon Server хоста само (`core/veyon/native.py`),
  нужен только закрытый ключ Veyon `veyon.key_name`. Миниатюры - постоянное соединение
  RFB (`VeyonBackend`), функции - короткое соединение на вызов (при сбое до отправки -
  veyon-cli, если он есть), окна просмотра и управления - окно VNC программы через туннель
  ядра;
- `webapi`: миниатюры и функции через WebAPI локальной службы Veyon (`veyon.webapi_url`),
  окна - `veyon-wcli remoteaccess`. Veyon готов к работе, если найден veyon-cli и запущена
  локальная служба Veyon (проверка кэшируется на 30 с). Соединение WebAPI с хостом одно и
  живёт между захватами (вход один раз, затем кадры по таймеру); соединения, к которым
  долго не обращались, закрывает фоновая очистка. Функции идут через уже открытое
  соединение WebAPI, иначе - через `veyon-cli feature start|stop <хост> <uid> [json]`;
  выход пользователя и вход всегда через CLI;
- `cli`: функции только через veyon-cli, миниатюры через WebAPI, окна - veyon-wcli.

Перед любым способом вызова функции проверяется порт Veyon Server хоста: выключенный хост
даёт мгновенный отказ. Перезапуск службы Veyon на хосте - по SSH. Окна veyon-wcli
принадлежат клиенту, открывшему их, и закрываются, когда клиент отключается.
"""

from __future__ import annotations

import glob
import hashlib
import json
import logging
import os
import re
import shutil
import struct
import subprocess
import sys
import threading
from core.context import CtxThread
import time
import zlib
from collections import deque
from dataclasses import dataclass, replace
from typing import Any, Callable

import requests

from core.commands.device import Device
from core.commands.subprocess_env import build_clean_env
from core.net.tcp import tcp_ping
from core.outcome import Outcome
from core.thumbnails.rfb import RfbError, RfbSession
from core.thumbnails.types import ThumbnailRequest, ThumbnailResult, ThumbnailStatus
from core.veyon import native, protocol
from core.veyon.rfb_bridge import (VeyonAccessControlError, VeyonAuthError, VeyonConnectError, VeyonRFBError,
                                   VeyonRFBHandshake)
from core.veyon.webapi import WebAPIClient

log = logging.getLogger(__name__)

# Свой путь к veyon-cli (нестандартная установка, тесты); файл .py запускается этим Python.
CLI_ENV = "DNO_VEYON_CLI"
# Свой каталог ключей Veyon с подкаталогами private и public (тесты).
KEYS_ENV = "DNO_VEYON_KEYS_DIR"

DEFAULT_WEBAPI_URL = "http://localhost:11080/api/v1/"
DEFAULT_KEY_NAME = "teacher"
DEFAULT_SERVER_PORT = 11100
TRANSPORTS = ("native", "webapi", "cli")
DEFAULT_TRANSPORT = "native"

_SC_RUNNING = re.compile(r":\s*4\s+RUNNING\b")
_SC_STOPPED = re.compile(r":\s*1\s+STOPPED\b")

# Закрытие соединений при выходе.
_SHUTDOWN_CLOSE_BUDGET_SEC = 3.0
_SHUTDOWN_CLOSE_THREADS = 16


@dataclass(frozen=True)
class VeyonEndpoint:
    """Параметры подключения, копируемые вместе до любой блокирующей операции."""

    url: str = DEFAULT_WEBAPI_URL
    server_port: int = DEFAULT_SERVER_PORT
    key_name: str = DEFAULT_KEY_NAME


@dataclass(frozen=True)
class VeyonSettings:
    endpoint: VeyonEndpoint = VeyonEndpoint()
    transport: str = DEFAULT_TRANSPORT
    thumbnail_interval: float = 5.0


def load_veyon_settings(document: Any) -> VeyonSettings:
    """Раздел `veyon` settings.json; неверные значения - по умолчанию."""
    section = document.get("veyon") if isinstance(document, dict) else None
    section = section if isinstance(section, dict) else {}
    thumbnails = document.get("thumbnails") if isinstance(document, dict) else None
    url = section.get("webapi_url")
    key = section.get("key_name")
    port = section.get("server_port")
    transport = section.get("transport")
    interval = thumbnails.get("interval_sec") if isinstance(thumbnails, dict) else None
    return VeyonSettings(
        endpoint=VeyonEndpoint(
            url=url if isinstance(url, str) and url else DEFAULT_WEBAPI_URL,
            server_port=port if type(port) is int and 1 <= port <= 65535 else DEFAULT_SERVER_PORT,
            key_name=key if isinstance(key, str) and key else DEFAULT_KEY_NAME,
        ),
        transport=transport if transport in TRANSPORTS else DEFAULT_TRANSPORT,
        thumbnail_interval=float(interval) if type(interval) in (int, float) and interval > 0 else 5.0,
    )


def find_veyon_cli(prefer_wcli: bool = sys.platform == "win32") -> str:
    """Путь к veyon-cli (veyon-wcli без консоли - только Windows): PATH, затем каталоги установки.

    Не найден - возвращается имя программы (поиск в PATH при запуске).
    """
    if sys.platform == "win32":
        exe_name = "veyon-wcli.exe" if prefer_wcli else "veyon-cli.exe"
    else:
        exe_name = "veyon-cli"
    found = shutil.which(exe_name)
    if found:
        return found
    if sys.platform == "win32":
        program_files = os.environ.get("ProgramFiles", r"C:\Program Files")
        program_files_x86 = os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)")
        search_dirs = [os.path.join(program_files, "Veyon"), os.path.join(program_files_x86, "Veyon")]
    elif sys.platform == "darwin":
        search_dirs = ["/Applications/Veyon", "/usr/local/bin", "/opt/veyon/bin"]
    else:
        search_dirs = ["/usr/bin", "/usr/local/bin", "/opt/veyon/bin", "/snap/bin"]
    for directory in search_dirs:
        candidate = os.path.join(directory, exe_name)
        if os.path.isfile(candidate):
            return candidate
    return exe_name


def keys_root() -> str:
    """Каталог ключей Veyon (подкаталоги private и public)."""
    override = os.environ.get(KEYS_ENV, "").strip()
    if override:
        return override
    if sys.platform == "win32":
        return os.path.join(os.environ.get("PROGRAMDATA", r"C:\ProgramData"), "Veyon", "keys")
    return "/etc/veyon/keys"


def veyon_env(headless: bool = True) -> dict[str, str] | None:
    """Окружение программ Veyon.

    Linux - без утечек PyInstaller, для вызовов без окна платформа offscreen. Windows -
    без QT_QPA_PLATFORM: у сборки Veyon нет плагина offscreen, с ним veyon-cli ничего не
    выводит, а veyon-wcli зависает (так запускаются клиент и ядро в тестах и снимках).
    """
    if sys.platform != "win32":
        return build_clean_env(headless=headless)
    if "QT_QPA_PLATFORM" not in os.environ:
        return None
    env = dict(os.environ)
    env.pop("QT_QPA_PLATFORM", None)
    return env


def _decode(data: bytes | str | None) -> str:
    if isinstance(data, bytes):
        return data.decode("utf-8", errors="replace")
    return data or ""


def is_black_frame(data: bytes) -> bool:
    """Полностью чёрный PNG (IDAT распаковывается, меньше 2% ненулевых байтов).

    JPEG и прочее не проверяются; меньше 200 байт - подозрительно, считается чёрным.
    """
    if not data or len(data) < 200:
        return True
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        return False
    idat = bytearray()
    offset = 8
    while offset + 8 <= len(data):
        length = struct.unpack(">I", data[offset:offset + 4])[0]
        if data[offset + 4:offset + 8] == b"IDAT":
            idat.extend(data[offset + 8:offset + 8 + length])
        offset += 8 + length + 4
    if not idat:
        return False
    try:
        raw = zlib.decompress(bytes(idat))
    except zlib.error:
        return False
    if not raw:
        return False
    non_zero = sum(1 for b in raw if b != 0)
    return non_zero < len(raw) * 0.02


class VeyonService:
    """Состояние Veyon оператора, пул соединений WebAPI и вызов функций на хостах."""

    # Функции Veyon: метод службы -> (uid, действие, ключи аргументов camelCase или None).
    FEATURE_CLI_MAP: dict[str, tuple[str, str, tuple[str, ...] | None]] = {
        "lock_screen": (WebAPIClient.FEATURE_SCREEN_LOCK, "start", None),
        "unlock_screen": (WebAPIClient.FEATURE_SCREEN_LOCK, "stop", None),
        "lock_input_devices": (WebAPIClient.FEATURE_LOCK_INPUT_DEVICES, "start", None),
        "unlock_input_devices": (WebAPIClient.FEATURE_LOCK_INPUT_DEVICES, "stop", None),
        "logoff_user": (WebAPIClient.FEATURE_USER_LOGOFF, "start", None),
        "login_user": (WebAPIClient.FEATURE_USER_LOGIN, "start", ("username", "password")),
        "start_app": (WebAPIClient.FEATURE_START_APP, "start", ("applications",)),
        "open_website": (WebAPIClient.FEATURE_OPEN_WEBSITE, "start", ("websiteUrls",)),
        "text_message": (WebAPIClient.FEATURE_TEXT_MESSAGE, "start", ("text", "icon")),
    }
    # Через WebAPI - только синхронные функции, не завершающие сеанс: выход через WebAPI
    # асинхронен (чёрный экран вместо экрана входа), вход надёжнее через CLI.
    WEBAPI_FEATURE_METHODS = frozenset({
        "lock_screen", "unlock_screen", "lock_input_devices", "unlock_input_devices",
        "start_app", "open_website", "text_message",
    })

    INSTALLED_CACHE_TTL = 30.0
    SERVICE_STATUS_CACHE_TTL = 5.0
    IDLE_SWEEP_TICK_SEC = 30.0
    IDLE_SWEEP_MIN_INTERVAL = 30.0
    CLI_FEATURE_TIMEOUT = 45
    SERVER_UNAVAILABLE = "Veyon Server недоступен (хост офлайн или порт закрыт)"

    def __init__(self, exec_ssh: Callable[[Device, str, int], tuple[str, bool]] | None = None) -> None:
        self._exec_ssh = exec_ssh
        self._settings = VeyonSettings()
        self._settings_lock = threading.Lock()
        self._installed_cache: bool | None = None
        self._installed_at = 0.0
        self._service_status_cache: str | None = None
        self._service_status_at = 0.0
        self._status_lock = threading.Lock()
        # Окна Veyon: хост -> (процесс, владелец - client_id).
        self._processes: dict[str, tuple[subprocess.Popen, str]] = {}
        self._processes_lock = threading.Lock()

        self._metrics: dict[str, Any] = {
            "total_captures": 0, "black_frames": 0, "server_port_closed": 0, "idle_sweeps": 0,
            "errors_by_code": {},
        }
        self._metrics_lock = threading.Lock()
        self._clients: dict[str, WebAPIClient] = {}
        self._host_locks: dict[str, threading.RLock] = {}
        self._global_lock = threading.Lock()
        self._last_use: dict[str, float] = {}
        self._feature_last_use: dict[str, float] = {}
        self._endpoints: dict[str, VeyonEndpoint] = {}
        self._session_keys: dict[str, tuple] = {}
        self._releases: dict[str, tuple] = {}
        self._auth_backoff: dict[str, tuple] = {}
        self._inflight: set[str] = set()
        self._inflight_lock = threading.Lock()
        self._shutdown = False
        self._sweeper: threading.Thread | None = None
        self._sweeper_stop = threading.Event()
        self._sweeper_wake = threading.Event()
        self._last_sweep_at = 0.0
        self._sweep_lock = threading.Lock()

    # --- Настройки -------------------------------------------------------------

    def configure(self, document: Any) -> None:
        settings = load_veyon_settings(document)
        with self._settings_lock:
            self._settings = settings

    @property
    def settings(self) -> VeyonSettings:
        with self._settings_lock:
            return self._settings

    def endpoint(self) -> VeyonEndpoint:
        return self.settings.endpoint

    # --- veyon-cli -------------------------------------------------------------

    @staticmethod
    def _cli_command(prefer_wcli: bool) -> list[str]:
        override = os.environ.get(CLI_ENV, "").strip()
        if override:
            return [sys.executable, override] if override.endswith(".py") else [override]
        return [find_veyon_cli(prefer_wcli)]

    def cli_gui(self) -> list[str]:
        """veyon-wcli на Windows (без консоли) - для окон Veyon."""
        return self._cli_command(sys.platform == "win32")

    def cli_console(self) -> list[str]:
        """veyon-cli с выводом в stdout/stderr."""
        return self._cli_command(False)

    def is_cli_available(self) -> bool:
        """veyon-cli найден на диске (служба Veyon может быть остановлена)."""
        path = self.cli_console()[-1]
        return bool(path) and os.path.sep in os.path.normpath(path) and os.path.isfile(path)

    @staticmethod
    def _run_kwargs(timeout: float) -> dict:
        kwargs: dict[str, Any] = {"capture_output": True, "timeout": timeout, "env": veyon_env(headless=True)}
        if sys.platform == "win32":
            kwargs["creationflags"] = subprocess.CREATE_NO_WINDOW
        return kwargs

    @staticmethod
    def cli_succeeded(returncode: int, stderr: str) -> bool:
        """veyon-wcli на Windows возвращает ненулевой код и при успехе, но stderr пуст."""
        return returncode == 0 or not (stderr or "").strip()

    # --- Состояние Veyon оператора ----------------------------------------------

    def invalidate_installed_cache(self) -> None:
        with self._status_lock:
            self._installed_cache = None
            self._installed_at = 0.0
            self._service_status_cache = None
            self._service_status_at = 0.0

    def get_service_status(self) -> str:
        """running, stopped или unknown (кэш 5 с)."""
        now = time.time()
        with self._status_lock:
            if self._service_status_cache is not None and now - self._service_status_at < self.SERVICE_STATUS_CACHE_TTL:
                return self._service_status_cache
        result = self._service_status_uncached()
        with self._status_lock:
            self._service_status_cache, self._service_status_at = result, now
        return result

    def _service_status_uncached(self) -> str:
        # Системная проверка; со своим veyon-cli (тесты) - только его ответ.
        if not os.environ.get(CLI_ENV):
            if sys.platform == "win32":
                try:
                    out = _decode(subprocess.run(["sc", "query", "VeyonService"], capture_output=True, timeout=5,
                                                 creationflags=subprocess.CREATE_NO_WINDOW).stdout)
                    # Подпись поля переведена («STATE», «Состояние» в OEM-кодировке), код и
                    # имя состояния - нет: «: 4  RUNNING», «: 1  STOPPED».
                    if _SC_RUNNING.search(out):
                        return "running"
                    if _SC_STOPPED.search(out):
                        return "stopped"
                except Exception:  # noqa: BLE001 - запасной путь ниже
                    pass
            else:
                try:
                    out = _decode(subprocess.run(["systemctl", "is-active", "veyon"], capture_output=True,
                                                 timeout=5, env=build_clean_env()).stdout).strip().lower()
                    if out == "active":
                        return "running"
                    if out in ("inactive", "failed", "dead"):
                        return "stopped"
                except Exception:  # noqa: BLE001
                    pass
        try:
            result = subprocess.run(self.cli_gui() + ["service", "status"], **self._run_kwargs(10))
        except Exception:  # noqa: BLE001 - нет veyon-cli или он не ответил
            return "unknown"
        output = (_decode(result.stdout) + " " + _decode(result.stderr)).lower()
        # Сначала признаки работы: «не работает» содержит «работает» и считается
        # запущенной службой (veyon-cli без прав администратора так отвечает и о работающей).
        if any(x in output for x in ("running", "работает", "active", "запущен")):
            return "running"
        if any(x in output for x in ("not running", "не работает", "inactive", "stopped", "dead", "остановлен")):
            return "stopped"
        if result.returncode == 0 and output.strip():
            return "running"
        if result.returncode != 0 and not output.strip():
            return "stopped"
        return "unknown"

    def is_installed(self) -> bool:
        """veyon-cli найден и локальная служба Veyon запущена (кэш 30 с)."""
        now = time.time()
        with self._status_lock:
            if self._installed_cache is not None and now - self._installed_at < self.INSTALLED_CACHE_TTL:
                return self._installed_cache
        try:
            result = self.is_cli_available() and self.get_service_status() == "running"
        except Exception:  # noqa: BLE001
            result = False
        with self._status_lock:
            self._installed_cache, self._installed_at = result, now
        return result

    def is_available(self) -> bool:
        """Veyon можно использовать выбранным способом: native - есть ключ, иначе - локальный Veyon."""
        if self.settings.transport == "native":
            return self.native_key() is not None
        return self.is_installed()

    def status(self, refresh: bool = False) -> dict:
        if refresh:
            self.invalidate_installed_cache()
        installed = self.is_installed()
        transport = self.settings.transport
        available = self.native_key() is not None if transport == "native" else installed
        return {"installed": installed, "cli": self.is_cli_available(), "service": self.get_service_status(),
                "transport": transport, "available": available}

    # --- Прямое подключение ------------------------------------------------------

    def native_key(self) -> native.VeyonKey | None:
        """Закрытый ключ Veyon для прямого подключения (None - не найден или не читается)."""
        path = self.find_key_file(self.endpoint().key_name)
        if path is None:
            return None
        try:
            with open(path, encoding="utf-8") as file:
                data = file.read()
        except (OSError, UnicodeError):
            return None
        return native.VeyonKey(os.path.basename(os.path.dirname(path)), data)

    def native_connect(self, client: RfbSession, host: str, port: int, deadline: float) -> None:
        """Рукопожатие Veyon и передача сокета RFB-клиенту миниатюр (ошибки - RfbError)."""
        key = self.native_key()
        if key is None:
            raise RfbError("veyon_key_missing", "auth_failed")
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise RfbError("deadline", "timeout")
        try:
            sock, server_init = native.handshake(host, port, key, connect_timeout=min(3.0, remaining),
                                                 access_timeout=remaining)
        except VeyonConnectError:
            raise RfbError("veyon_server_port_closed", "unavailable") from None
        except VeyonAuthError:
            raise RfbError("veyon_auth_failed", "auth_failed") from None
        except VeyonAccessControlError:
            raise RfbError("veyon_access_denied", "auth_failed") from None
        except VeyonRFBError:
            raise RfbError("veyon_handshake_failed", "unavailable") from None
        client.adopt_authenticated_socket(sock, server_init, deadline)

    def window_handshake(self, host: str, username: str = "") -> VeyonRFBHandshake:
        """Рукопожатие для окна VNC программы (ещё не начатое): `connect()` даёт (сокет,
        ServerInit), `cancel()` из другого потока прерывает его; ошибки - VeyonRFBError."""
        key = self.native_key()
        if key is None:
            raise VeyonAuthError("Закрытый ключ Veyon не найден")
        return native.window_handshake(host, self.endpoint().server_port, key, username=username)

    # --- Окна Veyon ------------------------------------------------------------

    def start_remote_access(self, host: str, mode: str, owner: str = "") -> Outcome:
        """Окно Veyon просмотра или управления хостом (`remoteaccess view|control`)."""
        if mode not in ("view", "control"):
            return Outcome(False, f"Неизвестный режим доступа: {mode}")
        if not host:
            return Outcome(False, "Не указан адрес хоста")
        self.stop_remote_access(host)
        command = self.cli_gui() + ["remoteaccess", mode, host]
        try:
            log.info("Veyon: %s для %s", mode, host)
            process = subprocess.Popen(command, env=veyon_env(headless=False))
        except FileNotFoundError:
            log.error("Veyon: veyon-cli не найден (%s)", command[-4])
            return Outcome(False, "veyon-cli не найден")
        except Exception as error:  # noqa: BLE001
            log.error("Veyon: окно %s для %s не запущено: %s", mode, host, error)
            return Outcome(False, str(error))
        with self._processes_lock:
            self._processes[host] = (process, owner)
        return Outcome(True)

    def stop_remote_access(self, host: str) -> bool:
        with self._processes_lock:
            entry = self._processes.pop(host, None)
        if entry is None:
            return False
        process = entry[0]
        try:
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait(timeout=2)
        except Exception as error:  # noqa: BLE001
            log.error("Veyon: окно %s не закрыто: %s", host, error)
        return True

    def stop_owner(self, owner: str) -> None:
        """Закрыть окна Veyon клиента, который отключился."""
        with self._processes_lock:
            hosts = [host for host, (_, who) in self._processes.items() if who == owner]
        for host in hosts:
            self.stop_remote_access(host)

    # --- Очистка соединений ----------------------------------------------------

    def _idle_ttl_sec(self) -> float:
        """max(90, 3 x интервал миниатюр): периодические опросы не попадают в окно простоя."""
        interval = self.settings.thumbnail_interval
        return max(90.0, interval * 3.0) if interval > 0 else 90.0

    def _touch(self, host: str, feature: bool = False) -> None:
        if not host:
            return
        with self._global_lock:
            if host not in self._clients:
                return
            now = time.monotonic()
            self._last_use[host] = now
            if feature:
                self._feature_last_use[host] = now

    def release_thumbnail_session(self, session_key: tuple) -> None:
        """Запросить закрытие без ожидания блокировки и сети."""
        if len(session_key) < 2 or session_key[0] != "veyon":
            return
        host = session_key[1]
        with self._global_lock:
            if self._session_keys.get(host) == session_key:
                self._releases[host] = session_key
        self._sweeper_wake.set()

    def sweep_idle_connections(self, max_idle_sec: float | None = None, *, now: float | None = None) -> int:
        """Закрыть соединения WebAPI, к которым долго не обращались; число закрытых."""
        ttl = float(max_idle_sec) if max_idle_sec is not None else self._idle_ttl_sec()
        now = time.monotonic() if now is None else now
        with self._global_lock:
            candidates = [host for host, last in self._last_use.items() if now - last > ttl or host in self._releases]
        closed = 0
        for host in candidates:
            with self._inflight_lock:
                if host in self._inflight:
                    continue
            lock = self._host_lock(host)
            if not lock.acquire(blocking=False):
                continue  # хост занят захватом или функцией: в следующий раз
            try:
                with self._global_lock:
                    last = self._last_use.get(host)
                    release = self._releases.get(host)
                    current = self._session_keys.get(host)
                    feature_last = self._feature_last_use.get(host)
                released = release is not None and release == current
                if last is None or (not released and now - last <= ttl):
                    continue
                # Соединение общее с функциями: недавно использованное функцией живёт до срока простоя.
                if feature_last is not None and now - feature_last <= ttl:
                    continue
                with self._global_lock:
                    client = self._clients.get(host)
                if client is None:
                    with self._global_lock:
                        self._last_use.pop(host, None)
                    continue
                self._close_client_locked(host)
                closed += 1
            finally:
                lock.release()
        if closed:
            self._inc_metric("idle_sweeps", closed)
            log.debug("Veyon: закрыто простаивающих соединений WebAPI: %s (дольше %.0f с)", closed, ttl)
        return closed

    def maybe_sweep_idle_connections(self) -> None:
        now = time.monotonic()
        with self._sweep_lock:
            if now - self._last_sweep_at < self.IDLE_SWEEP_MIN_INTERVAL:
                return
            self._last_sweep_at = now
        try:
            self.sweep_idle_connections()
        except Exception as error:  # noqa: BLE001
            log.debug("Veyon: очистка не удалась (%s)", type(error).__name__)

    def _ensure_sweeper(self) -> None:
        if self._sweeper_stop.is_set():
            return
        with self._sweep_lock:
            if self._sweeper is not None and self._sweeper.is_alive():
                return
            self._sweeper = CtxThread(target=self._sweeper_loop, name="veyon-idle-sweeper", daemon=True)
            self._sweeper.start()

    def _sweeper_loop(self) -> None:
        while not self._sweeper_stop.is_set():
            self._sweeper_wake.wait(self.IDLE_SWEEP_TICK_SEC)
            self._sweeper_wake.clear()
            if self._sweeper_stop.is_set():
                break
            try:
                self.sweep_idle_connections()
            except Exception as error:  # noqa: BLE001
                log.debug("Veyon: очистка (%s)", type(error).__name__)

    def shutdown(self) -> None:
        """Выход: окна Veyon, очистка и соединения WebAPI (не дольше 3 с)."""
        self._shutdown = True
        with self._processes_lock:
            hosts = list(self._processes)
        for host in hosts:
            self.stop_remote_access(host)
        self._sweeper_stop.set()
        self._sweeper_wake.set()
        thread = self._sweeper
        if thread is not None and thread is not threading.current_thread():
            thread.join(timeout=5)
        self.close_all_connections(_SHUTDOWN_CLOSE_BUDGET_SEC)
        with self._global_lock:
            self._auth_backoff.clear()

    # --- Миниатюры -------------------------------------------------------------

    def _inc_metric(self, key: str, amount: int = 1) -> None:
        with self._metrics_lock:
            value = self._metrics.get(key, 0)
            if isinstance(value, int):
                self._metrics[key] = value + amount

    def _inc_error(self, code: int) -> None:
        with self._metrics_lock:
            errors = self._metrics.setdefault("errors_by_code", {})
            errors[code] = errors.get(code, 0) + 1

    def get_metrics(self) -> dict:
        with self._metrics_lock:
            metrics = {k: (dict(v) if isinstance(v, dict) else v) for k, v in self._metrics.items()}
        with self._global_lock:
            metrics["sessions"] = len(self._clients)
        return metrics

    @staticmethod
    def endpoint_fingerprint(endpoint: VeyonEndpoint, transport: str) -> bytes:
        """Отпечаток в ключе сеанса миниатюр (совпадает с ключом `ThumbnailService`)."""
        return hashlib.sha256(f"{transport}\0{endpoint.url}\0{endpoint.key_name}".encode()).digest()

    @staticmethod
    def _failure(request: ThumbnailRequest | None, status: ThumbnailStatus, error_code: str) -> ThumbnailResult:
        return ThumbnailResult(backend="veyon", status=status,
                               config_version=request.config_version if request is not None else 0,
                               error_code=error_code)

    def _error_result(self, request: ThumbnailRequest | None, error: Exception) -> ThumbnailResult:
        if isinstance(error, WebAPIClient.Error):
            self._inc_error(error.code)
            statuses = {
                WebAPIClient.ERROR_INVALID_CREDENTIALS: ThumbnailStatus.AUTH_FAILED,
                WebAPIClient.ERROR_AUTH_FAILED: ThumbnailStatus.AUTH_FAILED,
                WebAPIClient.ERROR_AUTH_METHOD_NOT_AVAILABLE: ThumbnailStatus.UNSUPPORTED,
                WebAPIClient.ERROR_CONN_LIMIT_REACHED: ThumbnailStatus.BUSY,
                WebAPIClient.ERROR_CONN_TIMED_OUT: ThumbnailStatus.TIMEOUT,
                WebAPIClient.ERROR_UNSUPPORTED_IMAGE_FORMAT: ThumbnailStatus.UNSUPPORTED,
                WebAPIClient.ERROR_FRAMEBUFFER_NOT_AVAILABLE: ThumbnailStatus.UNAVAILABLE,
                WebAPIClient.ERROR_INVALID_CONNECTION: ThumbnailStatus.UNAVAILABLE,
            }
            return self._failure(request, statuses.get(error.code, ThumbnailStatus.PROTOCOL_ERROR),
                                 f"webapi_{error.code}")
        if isinstance(error, requests.Timeout):
            return self._failure(request, ThumbnailStatus.TIMEOUT, "webapi_timeout")
        if isinstance(error, requests.RequestException):
            return self._failure(request, ThumbnailStatus.UNAVAILABLE, "webapi_connection_error")
        # Тексты исключений, адреса и тела ответов в журнал не идут.
        log.debug("Veyon: сбой захвата (%s)", type(error).__name__)
        return self._failure(request, ThumbnailStatus.PROTOCOL_ERROR, "webapi_protocol_error")

    def get_thumbnail_result(self, host: str, request: ThumbnailRequest) -> ThumbnailResult:
        """Захват в рабочем потоке; кэш кадров - у службы миниатюр."""
        if self._shutdown:
            return self._failure(request, ThumbnailStatus.CANCELLED, "veyon_shutdown")
        if not host or host != request.host:
            return self._failure(request, ThumbnailStatus.UNAVAILABLE, "veyon_invalid_host")
        if request.format not in ("png", "jpeg"):
            return self._failure(request, ThumbnailStatus.UNSUPPORTED, "veyon_image_format")
        if not self.is_installed():
            return self._failure(request, ThumbnailStatus.UNAVAILABLE, "veyon_local_unavailable")
        endpoint = self.endpoint()
        fingerprint = self.endpoint_fingerprint(endpoint, self.settings.transport)
        if request.port != endpoint.server_port or (
            len(request.session_key) >= 4 and isinstance(request.session_key[3], bytes)
            and request.session_key[3] != fingerprint
        ):
            return self._failure(request, ThumbnailStatus.CANCELLED, "veyon_config_changed")
        self._ensure_sweeper()
        with self._inflight_lock:
            if host in self._inflight:
                return self._failure(request, ThumbnailStatus.BUSY, "veyon_inflight")
            self._inflight.add(host)
        lock = self._host_lock(host)
        if not lock.acquire(blocking=False):
            with self._inflight_lock:
                self._inflight.discard(host)
            return self._failure(request, ThumbnailStatus.BUSY, "veyon_inflight")
        try:
            # Новый захват отменяет ранее запрошенное закрытие (один раз, не при повторе).
            with self._global_lock:
                self._releases.pop(host, None)
            for attempt in range(2):
                client, failure = self._get_or_create_client(host, endpoint, request)
                if failure is not None:
                    return failure
                if client is None:
                    return self._failure(request, ThumbnailStatus.UNAVAILABLE, "veyon_client_unavailable")
                try:
                    data = client.get_image(width=request.width, height=request.height, format=request.format,
                                            compression=request.compression, quality=request.quality)
                except WebAPIClient.Error as error:
                    if error.code == WebAPIClient.ERROR_INVALID_CONNECTION and not attempt:
                        self._inc_error(error.code)
                        self._close_client_locked(host)
                        continue
                    return self._error_result(request, error)
                except requests.RequestException as error:
                    self._close_client_locked(host)
                    return self._error_result(request, error)
                except Exception as error:  # noqa: BLE001
                    return self._error_result(request, error)
                if self._shutdown or self.endpoint() != endpoint:
                    self._close_client_locked(host)
                    return self._failure(request, ThumbnailStatus.CANCELLED, "veyon_config_changed")
                self._touch(host)
                self._inc_metric("total_captures")
                if not data:
                    return self._failure(request, ThumbnailStatus.UNAVAILABLE, "veyon_empty_framebuffer")
                if is_black_frame(data):
                    self._inc_metric("black_frames")
                return ThumbnailResult(data=data, mime="image/" + request.format, backend="veyon",
                                       status=ThumbnailStatus.OK, frame_time=time.monotonic(),
                                       config_version=request.config_version)
            return self._failure(request, ThumbnailStatus.UNAVAILABLE, "webapi_2")
        finally:
            lock.release()
            with self._inflight_lock:
                self._inflight.discard(host)

    def _host_lock(self, host: str) -> threading.RLock:
        with self._global_lock:
            lock = self._host_locks.get(host)
            if lock is None:
                lock = self._host_locks[host] = threading.RLock()
            return lock

    def find_key_file(self, key_name: str) -> str | None:
        """Закрытый ключ Veyon: по имени из настроек, иначе первый найденный."""
        keys_dir = os.path.join(keys_root(), "private")
        configured = os.path.join(keys_dir, key_name, "key")
        if os.path.isfile(configured):
            return configured
        matches = glob.glob(os.path.join(keys_dir, "*", "key"))
        return matches[0] if matches else None

    def _get_or_create_client(self, host: str, endpoint: VeyonEndpoint, request: ThumbnailRequest | None
                              ) -> tuple[WebAPIClient | None, ThumbnailResult | None]:
        """Взять открытое соединение или войти заново (одна копия настроек на весь вызов)."""
        lock = self._host_lock(host)
        with lock:
            if self._shutdown:
                return None, self._failure(request, ThumbnailStatus.CANCELLED, "veyon_shutdown")
            session_key = request.session_key if request is not None else None
            with self._global_lock:
                existing = self._clients.get(host)
                old_endpoint = self._endpoints.get(host)
                old_session = self._session_keys.get(host)
                backoff = self._auth_backoff.get(host)
            if (existing is not None and existing.is_authenticated() and old_endpoint == endpoint
                    and (session_key is None or old_session == session_key)):
                self._touch(host)
                return existing, None
            if existing is not None:
                self._close_client_locked(host)
            if backoff is not None:
                failed_endpoint, failed_session, failure, retry_at = backoff
                if failed_endpoint == endpoint and failed_session == session_key and time.monotonic() < retry_at:
                    return None, replace(failure, config_version=request.config_version if request else 0)
                with self._global_lock:
                    self._auth_backoff.pop(host, None)
            if not tcp_ping(host, endpoint.server_port, timeout=1.0):
                self._inc_metric("server_port_closed")
                return None, self._failure(request, ThumbnailStatus.UNAVAILABLE, "veyon_server_port_closed")
            client, failure = self._create_client(host, endpoint, request)
            if self._shutdown or self.endpoint() != endpoint:
                if client is not None:
                    client.close_connection()
                return None, self._failure(request, ThumbnailStatus.CANCELLED, "veyon_config_changed")
            if failure is not None:
                if failure.status == ThumbnailStatus.AUTH_FAILED:
                    with self._global_lock:
                        self._auth_backoff[host] = (endpoint, session_key, failure, time.monotonic() + 30.0)
                return None, failure
            if client is None:
                return None, self._failure(request, ThumbnailStatus.UNAVAILABLE, "veyon_client_unavailable")
            with self._global_lock:
                self._clients[host] = client
                self._endpoints[host] = endpoint
                if session_key is not None:
                    self._session_keys[host] = session_key
            self._touch(host)
            return client, None

    def _create_client(self, host: str, endpoint: VeyonEndpoint, request: ThumbnailRequest | None
                       ) -> tuple[WebAPIClient | None, ThumbnailResult | None]:
        client = WebAPIClient(endpoint.url, host)
        successful = False
        try:
            key_file = self.find_key_file(endpoint.key_name)
            if key_file is None:
                return None, self._failure(request, ThumbnailStatus.AUTH_FAILED, "veyon_key_missing")
            with open(key_file, encoding="utf-8") as file:
                key_data = file.read()
            key_name = os.path.basename(os.path.dirname(key_file))
            if not client.authenticate_with_key_file(key_name, key_data):
                if client.last_auth_error is not None:
                    return None, self._error_result(request, client.last_auth_error)
                code = client.last_auth_error_code or "veyon_auth_failed"
                statuses = {
                    "webapi_timeout": ThumbnailStatus.TIMEOUT,
                    "webapi_connection_error": ThumbnailStatus.UNAVAILABLE,
                    "webapi_invalid_auth_response": ThumbnailStatus.PROTOCOL_ERROR,
                }
                return None, self._failure(request, statuses.get(code, ThumbnailStatus.AUTH_FAILED), code)
            # Холодный старт потока VNC на хосте: до 10 с.
            if not client.wait_for_framebuffer(timeout=10):
                return None, self._failure(request, ThumbnailStatus.TIMEOUT, "veyon_framebuffer_timeout")
            successful = True
            return client, None
        except requests.RequestException as error:
            return None, self._error_result(request, error)
        except (OSError, UnicodeError):
            return None, self._failure(request, ThumbnailStatus.AUTH_FAILED, "veyon_key_unreadable")
        except Exception as error:  # noqa: BLE001
            return None, self._error_result(request, error)
        finally:
            if not successful:
                client.close_connection()

    def _close_client_locked(self, host: str) -> None:
        with self._global_lock:
            client = self._clients.pop(host, None)
            self._last_use.pop(host, None)
            self._feature_last_use.pop(host, None)
            self._endpoints.pop(host, None)
            self._session_keys.pop(host, None)
            self._releases.pop(host, None)
        if client is not None:
            try:
                client.close_connection()
            except Exception as error:  # noqa: BLE001
                log.debug("Veyon: закрытие соединения (%s)", type(error).__name__)

    def close_connection(self, host: str) -> None:
        with self._host_lock(host):
            self._close_client_locked(host)

    def close_all_connections(self, deadline_sec: float | None = None) -> None:
        """Закрыть все соединения; с бюджетом - параллельно и не дольше него."""
        with self._global_lock:
            hosts = list(self._clients)
        if deadline_sec is None:
            for host in hosts:
                self.close_connection(host)
            return
        if not hosts:
            return
        queue = deque(hosts)

        def worker() -> None:
            while True:
                try:
                    host = queue.popleft()
                except IndexError:
                    return
                try:
                    self.close_connection(host)
                except Exception:  # noqa: BLE001
                    log.debug("Veyon: закрытие при выходе не удалось")

        threads = [CtxThread(target=worker, name="veyon-close", daemon=True)
                   for _ in range(min(_SHUTDOWN_CLOSE_THREADS, len(hosts)))]
        for thread in threads:
            thread.start()
        deadline = time.monotonic() + deadline_sec
        for thread in threads:
            thread.join(max(0.0, deadline - time.monotonic()))

    # --- Функции ---------------------------------------------------------------

    def lock_screen(self, device: Device) -> Outcome:
        return self.invoke_feature(device.host, "lock_screen")

    def unlock_screen(self, device: Device) -> Outcome:
        return self.invoke_feature(device.host, "unlock_screen")

    def lock_input_devices(self, device: Device) -> Outcome:
        return self.invoke_feature(device.host, "lock_input_devices")

    def unlock_input_devices(self, device: Device) -> Outcome:
        return self.invoke_feature(device.host, "unlock_input_devices")

    def logoff_user_webapi(self, device: Device) -> Outcome:
        """Выход пользователя штатной функцией Veyon (UserLogoffFeature)."""
        return self.invoke_feature(device.host, "logoff_user")

    def login_user(self, device: Device, username: str, password: str) -> Outcome:
        return self.invoke_feature(device.host, "login_user", (username, password))

    def start_app(self, device: Device, applications: str | list[str]) -> Outcome:
        return self.invoke_feature(device.host, "start_app", (applications,))

    def open_website(self, device: Device, url: str) -> Outcome:
        return self.invoke_feature(device.host, "open_website", (url,))

    def text_message(self, device: Device, text: str, icon: int = 1) -> Outcome:
        """icon: 1 - сведения, 2 - предупреждение, 3 - ошибка, 4 - вопрос."""
        return self.invoke_feature(device.host, "text_message", (text, icon))

    def restart_service_remote(self, device: Device) -> Outcome:
        """Перезапуск службы Veyon на хосте по SSH: у WebAPI такой функции нет."""
        if not device.host:
            return Outcome(False, "Не указан хост")
        if self._exec_ssh is None:
            return Outcome(False, "SSH недоступен")
        output, ok = self._exec_ssh(device, "systemctl restart veyon", 15)
        if ok:
            log.info("Veyon: служба перезапущена на %s", device.host)
            return Outcome(True)
        log.debug("Veyon: перезапуск службы на %s не удался: %s", device.host, output)
        return Outcome(False, "", output)

    @staticmethod
    def _feature_arguments(method_name: str, arg_keys: tuple[str, ...] | None, args: tuple | None) -> dict | None:
        if arg_keys is None or args is None:
            return None
        if method_name == "start_app" and isinstance(args[0], str):
            return {arg_keys[0]: [args[0]]}
        return dict(zip(arg_keys, args))

    def _ping_retried(self, host: str, port: int) -> bool:
        """Две попытки по 1,5 с: одиночная проверка мигает при загруженной сети."""
        if tcp_ping(host, port, timeout=1.5):
            return True
        time.sleep(0.3)
        return tcp_ping(host, port, timeout=1.5)

    def invoke_feature(self, host: str, method_name: str, args: tuple | None = None) -> Outcome:
        """Функция Veyon на хосте: WebAPI через открытое соединение, иначе veyon-cli."""
        if not host:
            return Outcome(False, "Не указан хост")
        settings = self.settings
        port = settings.endpoint.server_port
        # Проверка порта всегда: живое соединение WebAPI не гарантирует, что хост включён.
        with self._global_lock:
            live = self._clients.get(host)
            has_live = live is not None and live.is_authenticated()
        reachable = tcp_ping(host, port, timeout=1.0) if has_live else self._ping_retried(host, port)
        if not reachable:
            self._inc_metric("server_port_closed")
            log.debug("Veyon: %s на %s пропущена (порт %s закрыт)", method_name, host, port)
            return Outcome(False, self.SERVER_UNAVAILABLE)
        if settings.transport == "native":
            result = self._invoke_feature_native(host, port, method_name, args)
            if result is not None:
                return result
        elif settings.transport == "webapi" and method_name in self.WEBAPI_FEATURE_METHODS:
            result = self._invoke_feature_webapi(host, method_name, args)
            if result is not None:
                return result
        return self._invoke_feature_cli(host, method_name, args)

    def _invoke_feature_native(self, host: str, port: int, method_name: str, args: tuple | None) -> Outcome | None:
        """Функция напрямую; None - соединение не открылось и есть veyon-cli (запасной путь)."""
        builder = protocol.FEATURE_MESSAGES.get(method_name)
        if builder is None:
            return Outcome(False, f"Неизвестная функция Veyon: {method_name}")
        try:
            message = builder(tuple(args or ()))
        except (protocol.VeyonProtocolError, IndexError, TypeError, ValueError) as error:
            return Outcome(False, f"Неверные параметры функции Veyon: {error}")
        key = self.native_key()
        if key is None:
            if self.is_cli_available():
                return None
            return Outcome(False, f"Закрытый ключ Veyon «{self.endpoint().key_name}» не найден")
        try:
            native.run_feature(host, port, key, message)
        except native.VeyonFeatureUnconfirmed as error:
            # Функция могла выполниться: повтор через veyon-cli выполнил бы её второй раз.
            log.debug("Veyon: %s на %s не подтверждена: %s", method_name, host, error)
            return Outcome(False, "Veyon Server не подтвердил выполнение", str(error))
        except VeyonAuthError:
            return Outcome(False, f"Veyon Server хоста не принял ключ «{key.name}»")
        except VeyonAccessControlError as error:
            return Outcome(False, f"Доступ к хосту запрещён: {error}")
        except (VeyonRFBError, OSError) as error:
            log.debug("Veyon: %s на %s напрямую не удалась: %s", method_name, host, error)
            if self.is_cli_available():
                return None
            return Outcome(False, f"Нет связи с Veyon Server хоста {host}", str(error))
        log.info("Veyon: %s на %s: успех (напрямую)", method_name, host)
        return Outcome(True)

    def _invoke_feature_webapi(self, host: str, method_name: str, args: tuple | None) -> Outcome | None:
        """Через открытое соединение; None - запасной путь через CLI."""
        with self._host_lock(host):
            endpoint = self._endpoints.get(host)
            if endpoint is not None and endpoint != self.endpoint():
                self._close_client_locked(host)
                return None
            self._touch(host, feature=True)
            try:
                return self._invoke_feature_webapi_locked(host, method_name, args)
            finally:
                self._touch(host, feature=True)

    def _invoke_feature_webapi_locked(self, host: str, method_name: str, args: tuple | None) -> Outcome | None:
        entry = self.FEATURE_CLI_MAP.get(method_name)
        if entry is None:
            return Outcome(False, f"Неизвестная функция Veyon: {method_name}")
        feature_uid, action, arg_keys = entry
        arguments = self._feature_arguments(method_name, arg_keys, args)
        with self._global_lock:
            client = self._clients.get(host)
        if client is None or not client.is_authenticated():
            return None  # соединения нет: миниатюры выключены или хост был офлайн
        try:
            client.set_feature_status(feature_uid, action == "start", arguments)
            self._touch(host)
            log.info("Veyon: %s на %s: успех (WebAPI)", method_name, host)
            return Outcome(True)
        except WebAPIClient.Error as error:
            # Соединение истекло или лимит исчерпан - через CLI; прочие ошибки - отказ.
            if error.code in (WebAPIClient.ERROR_INVALID_CONNECTION, WebAPIClient.ERROR_CONN_LIMIT_REACHED):
                if error.code == WebAPIClient.ERROR_INVALID_CONNECTION:
                    self._close_client_locked(host)
                return None
            log.debug("Veyon: %s на %s: ошибка WebAPI %s", method_name, host, error.code)
            return Outcome(False, error.message)
        except (requests.Timeout, requests.ConnectionError) as error:
            # WebAPI не ответил: живое соединение больше не пропускало бы проверку порта.
            self._close_client_locked(host)
            if not self.is_cli_available():
                return Outcome(False, f"Veyon WebAPI не ответил на хосте {host} ({type(error).__name__}), "
                                      "CLI недоступен")
            return None
        except Exception as error:  # noqa: BLE001
            log.debug("Veyon: %s на %s: через CLI (%s)", method_name, host, type(error).__name__)
            return None

    def _invoke_feature_cli(self, host: str, method_name: str, args: tuple | None) -> Outcome:
        entry = self.FEATURE_CLI_MAP.get(method_name)
        if entry is None:
            log.error("Veyon: неизвестная функция %s", method_name)
            return Outcome(False, f"Неизвестная функция Veyon: {method_name}")
        feature_uid, action, arg_keys = entry
        arguments = self._feature_arguments(method_name, arg_keys, args)
        cli_args = ["feature", action, host, feature_uid]
        if arguments is not None:
            cli_args.append(json.dumps(arguments, ensure_ascii=False))
        # Подключение к Veyon Server и подтверждение - до 30 с.
        try:
            log.info("Veyon: %s на %s через veyon-cli", method_name, host)
            result = subprocess.run(self.cli_console() + cli_args, **self._run_kwargs(self.CLI_FEATURE_TIMEOUT))
        except subprocess.TimeoutExpired:
            return Outcome(False, "veyon-cli feature timeout")
        except FileNotFoundError:
            log.error("Veyon: veyon-cli не найден")
            return Outcome(False, "veyon-cli not found")
        except Exception as error:  # noqa: BLE001
            return Outcome(False, str(error))
        stderr = _decode(result.stderr)
        if self.cli_succeeded(result.returncode, stderr):
            log.info("Veyon: %s на %s: успех", method_name, host)
            return Outcome(True)
        log.debug("Veyon: %s на %s: код %s, %s", method_name, host, result.returncode, stderr.strip()[:200])
        return Outcome(False, stderr.strip(), _decode(result.stdout) + stderr)
