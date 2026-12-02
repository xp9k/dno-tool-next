"""Проверка TCP-порта внутри уже занятого рабочего потока (функции Veyon)."""

from __future__ import annotations

import socket


def tcp_ping(host: str, port: int, timeout: float = 2.0) -> bool:
    """Порт принимает соединение; любая сетевая ошибка - False, исключений нет."""
    sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    sock.settimeout(timeout)
    try:
        return sock.connect_ex((host, int(port))) == 0
    except Exception:  # noqa: BLE001 - результат проверки, а не ошибка
        return False
    finally:
        sock.close()
