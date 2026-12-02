"""Состояние службы ядра и служебный запуск ядра для её установки и удаления.

Windows - `sc.exe` (служба `dno-core`, LocalSystem), Linux - systemd (`dno-core.service`:
из пакета RPM, иначе свой unit в /etc/systemd/system). Состояние читает любое ядро (`status`).
Действия над службой (запуск, остановка, автозапуск, установка, удаление) выполняет программа
(клиент): права есть у неё, а не у ядра, и запрос прав (UAC, pkexec) идёт в сеансе человека.
Установка и удаление - служебный запуск ядра `--service-admin install|uninstall` (`admin_main`),
уже с правами: все шаги за один запрос.

`DNO_SERVICE_TOOL=<скрипт>` - поддельные sc/systemctl для тестов: скрипт получает
команду и её аргументы.
"""

from __future__ import annotations

import json
import logging
import os
import subprocess
import sys
from pathlib import Path
from typing import Any

from core.errors import CoreError
from protocol import paths

log = logging.getLogger(__name__)

SERVICE_NAME = "dno-core"
DISPLAY_NAME = "DNO Tool Core"
TOOL_ENV = "DNO_SERVICE_TOOL"
UNIT_PATHS = (Path("/usr/lib/systemd/system/dno-core.service"), Path("/etc/systemd/system/dno-core.service"))
CUSTOM_UNIT = Path("/etc/systemd/system/dno-core.service")
UNIT_ENV = "DNO_SERVICE_UNIT"  # тесты: свой unit вместо /etc/systemd/system/dno-core.service


def _custom_unit() -> Path:
    override = os.environ.get(UNIT_ENV, "").strip()
    return Path(override) if override else CUSTOM_UNIT


class ServiceError(CoreError):
    code = "service"
    status = 500


def service_command() -> list[str]:
    """Команда запуска службы: собранное ядро или Python с точкой входа из исходников."""
    if getattr(sys, "frozen", False):
        return [sys.executable, "--service"]
    entry = paths.program_dir() / "packaging" / "dno_core_entry.py"
    if sys.platform == "win32" and sys.prefix != sys.base_prefix:
        # python.exe виртуального окружения Windows - перенаправитель: ядро работало бы в его
        # дочернем процессе, а SCM ждёт ответа от процесса, который запустил сам (ошибка 1053).
        # Поэтому служба запускает базовый интерпретатор с библиотеками окружения.
        import sysconfig

        python = getattr(sys, "_base_executable", "") or sys.executable
        return [python, str(entry), f"--site-packages={sysconfig.get_paths()['purelib']}", "--service"]
    return [sys.executable, str(entry), "--service"]


def _run(program: str, *args: str, timeout: float = 60) -> tuple[int, str]:
    tool = os.environ.get(TOOL_ENV, "").strip()
    cmd = [sys.executable, tool, program, *args] if tool else [program, *args]
    kwargs: dict[str, Any] = {"capture_output": True, "timeout": timeout}
    if sys.platform == "win32":
        kwargs["creationflags"] = subprocess.CREATE_NO_WINDOW
    try:
        result = subprocess.run(cmd, **kwargs)
    except FileNotFoundError:
        return 127, f"Не найдена программа {program}"
    except subprocess.TimeoutExpired:
        return 124, f"{program}: превышено время ожидания"
    raw = (result.stdout or b"") + (result.stderr or b"")
    for encoding in ("utf-8", "cp866", "cp1251"):
        try:
            text = raw.decode(encoding)
            break
        except UnicodeDecodeError:
            continue
    else:
        text = raw.decode("utf-8", "replace")
    return result.returncode, text.strip()


def _check(code: int, text: str, what: str) -> None:
    if code != 0:
        raise ServiceError(f"{what}: {text or f'код {code}'}")


def _windows() -> bool:
    return sys.platform == "win32" and not os.environ.get(TOOL_ENV, "").strip().endswith("systemctl.py")


def discovery() -> dict[str, Any] | None:
    """Файл обнаружения службы (системный каталог) или None."""
    try:
        return json.loads(paths.discovery_file(paths.system_dir()).read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return None


def status() -> dict[str, Any]:
    """Состояние службы для окна «Настройки ядра» (вкладка «Состояние»)."""
    out: dict[str, Any] = {"name": SERVICE_NAME, "installed": False, "running": False, "autostart": False,
                           "command": "", "program_dir": "", "this_program": str(paths.program_dir()),
                           "platform": "windows" if _windows() else "linux", "error": ""}
    if _windows():
        code, text = _run("sc", "query", SERVICE_NAME)
        if code != 0:
            return out
        out["installed"] = True
        out["running"] = "RUNNING" in text
        code, config = _run("sc", "qc", SERVICE_NAME)
        if code == 0:
            out["autostart"] = "AUTO_START" in config
            for line in config.splitlines():
                key, _, value = line.strip().partition(":")
                if key.strip() == "BINARY_PATH_NAME":
                    out["command"] = value.strip()
    else:
        code, text = _run("systemctl", "show", SERVICE_NAME, "--property=LoadState,ActiveState,UnitFileState,ExecStart")
        props = dict(line.split("=", 1) for line in text.splitlines() if "=" in line)
        if code != 0 or props.get("LoadState") in (None, "not-found"):
            return out
        out["installed"] = True
        out["running"] = props.get("ActiveState") == "active"
        out["autostart"] = props.get("UnitFileState") == "enabled"
        out["command"] = props.get("ExecStart", "")
    out["program_dir"] = _program_dir_of(out["command"])
    info = discovery()
    if info and out["running"]:
        out.update(pid=info.get("pid"), port=info.get("port"), version=info.get("version"))
    return out


def _program_dir_of(command: str) -> str:
    """Каталог программы из командной строки службы (для предупреждения о другой копии)."""
    text = command.strip()
    if text.startswith("{"):
        # systemd: { path=/opt/...; argv[]=... }
        for part in text.strip("{} ").split(";"):
            key, _, value = part.strip().partition("=")
            if key == "path":
                text = value
                break
    if text.startswith('"'):
        text = text[1:].split('"', 1)[0]
    else:
        text = text.split(" ", 1)[0]
    if not text:
        return ""
    # Путь другой системы тоже разбирается: разделитель - последний / или \.
    cut = max(text.rfind("/"), text.rfind("\\"))
    if text[cut + 1:].lower().startswith("python"):
        return ""
    return text[:cut] if cut > 0 else ""


def _quoted(cmd: list[str]) -> str:
    return " ".join(f'"{part}"' if " " in part or not part.startswith("--") else part for part in cmd)


def _install(autostart: bool) -> dict[str, Any]:
    from core.storage.location import protect_system_dir

    protect_system_dir(paths.system_dir())
    if _windows():
        cmd = service_command()
        _check(*_run("sc", "create", SERVICE_NAME, "binPath=", _quoted(cmd), "start=",
                     "auto" if autostart else "demand", "DisplayName=", DISPLAY_NAME), "Установка службы")
        _run("sc", "description", SERVICE_NAME, "Ядро DNO Tool: системные данные, веб-сервер и ноды")
        _run("sc", "failure", SERVICE_NAME, "reset=", "86400", "actions=", "restart/5000/restart/30000//")
    else:
        if not UNIT_PATHS[0].exists():
            _custom_unit().write_text(unit_text(service_command()), encoding="utf-8")
        _check(*_run("systemctl", "daemon-reload"), "systemctl daemon-reload")
        if autostart:
            _check(*_run("systemctl", "enable", SERVICE_NAME), "Автозапуск службы")
    return status()


def _stop() -> None:
    """Остановка службы (вызывается уже с правами: из удаления)."""
    _check(*_run("sc" if _windows() else "systemctl", "stop", SERVICE_NAME), "Остановка службы")


def _uninstall() -> dict[str, Any]:
    current = status()
    if not current["installed"]:
        return current
    if current["running"]:
        _stop()
    if _windows():
        _check(*_run("sc", "delete", SERVICE_NAME), "Удаление службы")
    else:
        _run("systemctl", "disable", SERVICE_NAME)
        unit = _custom_unit()
        if unit.exists() and not UNIT_PATHS[0].exists():
            unit.unlink()
        _run("systemctl", "daemon-reload")
    return status()


def admin_main(action: str, *args: str) -> int:
    """Тело `--service-admin`: выполняется уже с правами администратора, итог - код возврата.

    args - значение параметра `--service-autostart` (`0` или `1`)."""
    try:
        if action == "install":
            _install(not args or args[0] != "0")
        elif action == "uninstall":
            _uninstall()
        else:
            print(f"Неизвестное действие: {action}", file=sys.stderr)
            return 2
    except (CoreError, OSError) as error:
        print(getattr(error, "message", str(error)), file=sys.stderr)
        return 1
    return 0


def unit_text(cmd: list[str]) -> str:
    """Unit systemd для установки без пакета (пакет кладёт свой в /usr/lib/systemd/system)."""
    return (
        "[Unit]\n"
        f"Description={DISPLAY_NAME}\n"
        "After=network-online.target\n"
        "Wants=network-online.target\n\n"
        "[Service]\n"
        "Type=simple\n"
        f"ExecStart={' '.join(cmd)}\n"
        "StateDirectory=dno-tool\n"
        "RuntimeDirectory=dno-tool\n"
        "RuntimeDirectoryMode=0755\n"
        "UMask=0077\n"
        "Restart=on-failure\n"
        "RestartSec=5\n"
        "KillSignal=SIGTERM\n"
        "TimeoutStopSec=40\n\n"
        "[Install]\n"
        "WantedBy=multi-user.target\n"
    )
