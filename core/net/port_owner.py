"""Кто занял порт веб-сервера или ноды и какой порт свободен рядом.

Порты машинные, а ядер на машине может быть несколько: служба (системные данные) и ядра
программ пользователей (их данные). Если сервер не запустился из-за занятого порта, ядро
спрашивает владельца по loopback (`/api/instance` веб-сервера, `/api/node/instance`
сервера ноды отвечают только с этого же компьютера), иначе ищет процесс через psutil.
Порт меняет человек: окно предлагает ближайший свободный (`free_port_near`).
"""

from __future__ import annotations

import logging
import re
import socket
from collections.abc import Iterable
from typing import Any

log = logging.getLogger(__name__)

PROBE_TIMEOUT_SEC = 1.0
SEARCH_SPAN = 100
ADDRESS_IN_USE = {10048, 98, 48}
# В Windows порт, занятый процессом другого пользователя, даёт WSAEACCES.
ACCESS_DENIED = {10013, 13}
_ERRNO = re.compile(r"\[(?:Errno|WinError) (\d+)\]")

LOOPBACK = {"127.0.0.1", "::1", "localhost"}


def is_loopback(host: str | None) -> bool:
    """Запрос с этого же компьютера (сведения о себе отдаются только ему)."""
    return (host or "") in LOOPBACK


def _describe_instance(info: dict[str, Any], role: str) -> str:
    what = "веб-сервер DNO" if role == "web" else "сервер ноды DNO"
    if info.get("service"):
        return f"{what} службы ядра (системные данные)"
    data = "системные данные" if info.get("storage") == "system" else "пользовательские данные"
    user = str(info.get("user") or "").strip()
    return f"{what} пользователя {user} ({data})" if user else f"{what} другой программы ({data})"


def _probe_instance(port: int) -> dict[str, Any] | None:
    """Спросить сервер DNO на порту по loopback: веб (HTTPS или HTTP) или нода (HTTPS)."""
    import httpx

    attempts = (("https", "/api/instance", "web"), ("http", "/api/instance", "web"),
                ("https", "/api/node/instance", "node"))
    for scheme, path, role in attempts:
        try:
            response = httpx.get(f"{scheme}://127.0.0.1:{port}{path}", verify=False, timeout=PROBE_TIMEOUT_SEC,
                                 follow_redirects=False)
        except Exception:  # noqa: BLE001 - не наш сервер или другой протокол
            continue
        if response.status_code != 200:
            continue
        try:
            info = response.json()
        except ValueError:
            continue
        if isinstance(info, dict) and info.get("app") == "dno-tool":
            role = str(info.get("role") or role)
            kind = "dno-web" if role == "web" else "dno-node"
            return {"kind": kind, "storage": str(info.get("storage") or ""), "user": str(info.get("user") or ""),
                    "service": bool(info.get("service")), "pid": 0, "process": "",
                    "text": _describe_instance(info, role)}
    return None


def _probe_process(port: int) -> dict[str, Any] | None:
    """Процесс, слушающий порт (имя и пользователь могут быть недоступны без прав)."""
    import psutil

    try:
        connections = psutil.net_connections(kind="tcp")
    except (psutil.Error, OSError):
        return None
    for connection in connections:
        # Слушающий сокет: без удалённого адреса (в Windows psutil иногда даёт состояние NONE).
        if (connection.raddr or connection.status not in (psutil.CONN_LISTEN, psutil.CONN_NONE)
                or not connection.laddr or connection.laddr.port != port):
            continue
        pid = connection.pid or 0
        name = user = ""
        if pid:
            try:
                process = psutil.Process(pid)
                name = process.name()
                user = process.username()
            except (psutil.Error, OSError):
                pass
        text = f"программа {name} (PID {pid})" if name else (f"процесс PID {pid}" if pid else "неизвестная программа")
        if user:
            text += f", пользователь {user}"
        return {"kind": "other", "storage": "", "user": user, "service": False, "pid": pid, "process": name,
                "text": text}
    return None


def port_owner(port: int) -> dict[str, Any] | None:
    """Кто слушает порт: сервер DNO (с пользователем и местом хранения) или другой процесс."""
    return _probe_instance(port) or _probe_process(port)


def port_free(port: int) -> bool:
    for family, host in ((socket.AF_INET, "0.0.0.0"), (socket.AF_INET, "127.0.0.1")):
        with socket.socket(family, socket.SOCK_STREAM) as sock:
            if hasattr(socket, "SO_EXCLUSIVEADDRUSE"):
                sock.setsockopt(socket.SOL_SOCKET, socket.SO_EXCLUSIVEADDRUSE, 1)
            try:
                sock.bind((host, port))
            except OSError:
                return False
    return True


def free_port_near(port: int, avoid: Iterable[int] = ()) -> int:
    """Первый свободный порт после port (кроме avoid); 0 - не найден."""
    skip = {int(value) for value in avoid if value}
    for candidate in range(port + 1, min(port + 1 + SEARCH_SPAN, 65536)):
        if candidate not in skip and port_free(candidate):
            return candidate
    return 0


def error_code(detail: str) -> int | None:
    match = _ERRNO.search(detail or "")
    return int(match.group(1)) if match else None


def port_conflict(port: int, outcome: str, detail: str) -> tuple[str, dict | None]:
    """Разбор неудачного запуска: (текст причины или "", владелец порта с полем port).

    Пустой текст - порт не занят (причина другая, её даёт startup_failure_message).
    Свободный порт считается при каждом показе состояния (suggested_port): пока человек
    решает, соседние серверы могут занять или освободить порты."""
    if outcome != "exited":
        return "", None
    code = error_code(detail)
    if code not in ADDRESS_IN_USE and code not in ACCESS_DENIED:
        return "", None
    owner = port_owner(port)
    if owner is None:
        if code in ACCESS_DENIED:
            # Никто не слушает: порт зарезервирован системой, это не конфликт с соседом.
            return "", None
        owner = {"kind": "", "storage": "", "user": "", "service": False, "pid": 0, "process": "",
                 "text": "неизвестная программа"}
    log.info("Порт %s занят: %s", port, owner["text"])
    return f"Порт {port} занят: {owner['text']}.", {**owner, "port": port}


def suggested_port(conflict: dict | None, avoid: Iterable[int] = ()) -> int:
    """Ближайший свободный порт для сервера с занятым портом; 0 - конфликта нет или порт не найден."""
    if not conflict or not conflict.get("port"):
        return 0
    return free_port_near(int(conflict["port"]), avoid)
