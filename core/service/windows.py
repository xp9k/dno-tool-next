"""Служба Windows на ctypes (без pywin32).

`dno-core --service` под SCM: процесс регистрирует обработчик команд службы, сообщает
состояние SERVICE_RUNNING и запускает ядро в главном потоке диспетчера. Команды STOP и
SHUTDOWN вызывают request_shutdown ядра; по завершении ядра служба сообщает STOPPED.
"""

from __future__ import annotations

import ctypes
import logging
import threading
from collections.abc import Callable
from ctypes import wintypes

log = logging.getLogger(__name__)

SERVICE_NAME = "dno-core"
SERVICE_WIN32_OWN_PROCESS = 0x10
SERVICE_STOPPED = 1
SERVICE_START_PENDING = 2
SERVICE_STOP_PENDING = 3
SERVICE_RUNNING = 4
SERVICE_ACCEPT_STOP = 0x1
SERVICE_ACCEPT_SHUTDOWN = 0x4
SERVICE_CONTROL_STOP = 1
SERVICE_CONTROL_INTERROGATE = 4
SERVICE_CONTROL_SHUTDOWN = 5
NO_ERROR = 0
ERROR_FAILED_SERVICE_CONTROLLER_CONNECT = 1063


class SERVICE_STATUS(ctypes.Structure):  # noqa: N801 - имя из Windows API
    _fields_ = [
        ("dwServiceType", wintypes.DWORD),
        ("dwCurrentState", wintypes.DWORD),
        ("dwControlsAccepted", wintypes.DWORD),
        ("dwWin32ExitCode", wintypes.DWORD),
        ("dwServiceSpecificExitCode", wintypes.DWORD),
        ("dwCheckPoint", wintypes.DWORD),
        ("dwWaitHint", wintypes.DWORD),
    ]


HANDLER_EX = ctypes.WINFUNCTYPE(wintypes.DWORD, wintypes.DWORD, wintypes.DWORD, wintypes.LPVOID, wintypes.LPVOID)
SERVICE_MAIN = ctypes.WINFUNCTYPE(None, wintypes.DWORD, ctypes.POINTER(wintypes.LPWSTR))


class SERVICE_TABLE_ENTRY(ctypes.Structure):  # noqa: N801
    _fields_ = [("lpServiceName", wintypes.LPWSTR), ("lpServiceProc", SERVICE_MAIN)]


def run_as_service(run: Callable[[], int], stop: Callable[[], None]) -> int | None:
    """Выполнить run под SCM; None - процесс запущен не диспетчером служб (обычный запуск)."""
    advapi = ctypes.WinDLL("advapi32", use_last_error=True)
    advapi.RegisterServiceCtrlHandlerExW.restype = wintypes.HANDLE
    advapi.RegisterServiceCtrlHandlerExW.argtypes = [wintypes.LPCWSTR, HANDLER_EX, wintypes.LPVOID]
    advapi.SetServiceStatus.argtypes = [wintypes.HANDLE, ctypes.POINTER(SERVICE_STATUS)]
    advapi.StartServiceCtrlDispatcherW.argtypes = [ctypes.POINTER(SERVICE_TABLE_ENTRY)]

    result: dict[str, int] = {"code": 0}
    state = {"handle": None}
    status = SERVICE_STATUS(SERVICE_WIN32_OWN_PROCESS, SERVICE_START_PENDING, 0, NO_ERROR, 0, 0, 10000)
    lock = threading.Lock()

    def report(current: int, accepted: int = 0, wait_hint: int = 0, exit_code: int = 0) -> None:
        with lock:
            status.dwCurrentState = current
            status.dwControlsAccepted = accepted
            status.dwWaitHint = wait_hint
            status.dwServiceSpecificExitCode = exit_code
            status.dwWin32ExitCode = 1066 if exit_code else NO_ERROR  # ERROR_SERVICE_SPECIFIC_ERROR
            status.dwCheckPoint += 1
            if state["handle"]:
                advapi.SetServiceStatus(state["handle"], ctypes.byref(status))

    @HANDLER_EX
    def handler(control, _event, _data, _context):
        if control in (SERVICE_CONTROL_STOP, SERVICE_CONTROL_SHUTDOWN):
            report(SERVICE_STOP_PENDING, wait_hint=30000)
            threading.Thread(target=stop, name="service-stop", daemon=True).start()
        elif control == SERVICE_CONTROL_INTERROGATE:
            report(status.dwCurrentState, status.dwControlsAccepted)
        return NO_ERROR

    @SERVICE_MAIN
    def service_main(_argc, _argv):
        state["handle"] = advapi.RegisterServiceCtrlHandlerExW(SERVICE_NAME, handler, None)
        if not state["handle"]:
            log.error("Служба: обработчик не зарегистрирован (%s)", ctypes.get_last_error())
            return
        report(SERVICE_RUNNING, SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN)
        try:
            result["code"] = run()
        except Exception:  # noqa: BLE001
            log.exception("Служба: ядро завершилось с ошибкой")
            result["code"] = 1
        report(SERVICE_STOPPED, exit_code=result["code"])

    table = (SERVICE_TABLE_ENTRY * 2)(SERVICE_TABLE_ENTRY(SERVICE_NAME, service_main), SERVICE_TABLE_ENTRY(None, SERVICE_MAIN()))
    if not advapi.StartServiceCtrlDispatcherW(table):
        if ctypes.get_last_error() == ERROR_FAILED_SERVICE_CONTROLLER_CONNECT:
            return None
        raise OSError(ctypes.get_last_error(), "StartServiceCtrlDispatcherW")
    return result["code"]
