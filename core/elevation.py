"""Команды с правами администратора на машине оператора: UAC в Windows, pkexec в Linux.

Ядро запущено без прав, поэтому изменение настроек и ключей Veyon, управление его
службой выполняются через системный запрос авторизации: пользователь подтверждает или
отклоняет его в диалоге. Повышенный процесс в Windows не отдаёт вывод, только код
возврата, поэтому итог проверяют чтением фактического состояния.

`DNO_NO_ELEVATION=1` - команды без повышения (тесты, ядро с правами администратора).
"""

from __future__ import annotations

import os
import subprocess
import sys
import time

NO_ELEVATION_ENV = "DNO_NO_ELEVATION"


def is_running_elevated() -> bool:
    if sys.platform == "win32":
        try:
            import ctypes

            return bool(ctypes.windll.shell32.IsUserAnAdmin())
        except Exception:  # noqa: BLE001
            return False
    try:
        return os.geteuid() == 0
    except AttributeError:
        return False


def can_elevate() -> bool:
    """Есть чем запросить права: UAC в Windows, pkexec в Linux (или повышение отключено переменной)."""
    if os.environ.get(NO_ELEVATION_ENV):
        return True
    if sys.platform == "win32":
        return True
    import shutil

    return shutil.which("pkexec") is not None


def _direct(cmd: list[str], timeout: float, env: dict | None) -> tuple[bool, str]:
    try:
        kwargs: dict = {"capture_output": True, "timeout": timeout, "env": env}
        if sys.platform == "win32":
            kwargs["creationflags"] = subprocess.CREATE_NO_WINDOW
        result = subprocess.run(cmd, **kwargs)
    except FileNotFoundError:
        return False, f"Команда не найдена: {cmd[0]}"
    except subprocess.TimeoutExpired:
        return False, f"Превышено время ожидания ({int(timeout)} сек)"
    except Exception as error:  # noqa: BLE001
        return False, str(error)
    if result.returncode == 0:
        return True, ""
    err = (result.stderr or b"").decode("utf-8", errors="replace").strip()
    return False, err or f"Команда завершилась с кодом {result.returncode}"


def run_elevated(cmd: list[str], timeout: float = 120.0, env: dict | None = None) -> tuple[bool, str]:
    """Выполнить команду с повышением прав; (успех, текст ошибки для показа)."""
    if is_running_elevated() or os.environ.get(NO_ELEVATION_ENV):
        return _direct(cmd, timeout, env)
    if sys.platform == "win32":
        return _run_elevated_windows(cmd, timeout)
    return _run_elevated_pkexec(cmd, timeout, env)


def _run_elevated_windows(cmd: list[str], timeout: float) -> tuple[bool, str]:
    """ShellExecuteExW с «runas» и ожиданием процесса; вывод недоступен, код - да."""
    import ctypes
    from ctypes import wintypes

    class ShellExecuteInfo(ctypes.Structure):
        _fields_ = [
            ("cbSize", wintypes.DWORD),
            ("fMask", ctypes.c_ulong),
            ("hwnd", wintypes.HWND),
            ("lpVerb", wintypes.LPCWSTR),
            ("lpFile", wintypes.LPCWSTR),
            ("lpParameters", wintypes.LPCWSTR),
            ("lpDirectory", wintypes.LPCWSTR),
            ("nShow", ctypes.c_int),
            ("hInstApp", wintypes.HINSTANCE),
            ("lpIDList", ctypes.c_void_p),
            ("lpClass", wintypes.LPCWSTR),
            ("hkeyClass", wintypes.HKEY),
            ("dwHotKey", wintypes.DWORD),
            ("hIconOrMonitor", wintypes.HANDLE),
            ("hProcess", wintypes.HANDLE),
        ]

    see_mask_nocloseprocess = 0x00000040
    error_cancelled = 1223
    params = subprocess.list2cmdline(cmd[1:])
    info = ShellExecuteInfo()
    info.cbSize = ctypes.sizeof(ShellExecuteInfo)
    info.fMask = see_mask_nocloseprocess
    info.lpVerb = "runas"
    info.lpFile = cmd[0]
    info.lpParameters = params or None
    info.nShow = 0  # SW_HIDE
    kernel32 = ctypes.windll.kernel32
    try:
        if not ctypes.windll.shell32.ShellExecuteExW(ctypes.byref(info)):
            code = ctypes.GetLastError()
            if code == error_cancelled:
                return False, "Запрос UAC отклонён"
            return False, f"Не удалось запустить с правами администратора (код {code})"
    except Exception as error:  # noqa: BLE001
        return False, str(error)
    # Пользователь мог не сразу подтвердить запрос.
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        state = kernel32.WaitForSingleObject(info.hProcess, 300)
        if state == 0:
            exit_code = wintypes.DWORD(0)
            readable = kernel32.GetExitCodeProcess(info.hProcess, ctypes.byref(exit_code))
            kernel32.CloseHandle(info.hProcess)
            if not readable:
                return True, ""
            code = exit_code.value
            if code >= 0x80000000:  # veyon-cli возвращает -1 как 0xFFFFFFFF
                code -= 0x100000000
            if code == 0:
                return True, ""
            return False, f"Команда завершилась с кодом {code} (вывод повышенного процесса недоступен)"
        if state == 0x80:  # WAIT_ABANDONED
            kernel32.CloseHandle(info.hProcess)
            return False, "Ожидание процесса прервано"
    kernel32.TerminateProcess(info.hProcess, 1)
    kernel32.CloseHandle(info.hProcess)
    return False, f"Превышено время ожидания ({int(timeout)} сек)"


def _run_elevated_pkexec(cmd: list[str], timeout: float, env: dict | None) -> tuple[bool, str]:
    try:
        result = subprocess.run(["pkexec", *cmd], capture_output=True, timeout=timeout, env=env)
    except FileNotFoundError:
        return False, "pkexec не найден в системе"
    except subprocess.TimeoutExpired:
        return False, f"Превышено время ожидания ({int(timeout)} сек)"
    except Exception as error:  # noqa: BLE001
        return False, str(error)
    if result.returncode == 0:
        return True, ""
    if result.returncode == 126:
        return False, "Авторизация отклонена"
    if result.returncode == 127:
        return False, "Не удалось запустить диалог авторизации (polkit-агент не найден)"
    err = (result.stderr or b"").decode("utf-8", errors="replace").strip()
    return False, err or f"Команда завершилась с кодом {result.returncode}"
