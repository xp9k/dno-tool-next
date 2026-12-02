"""Порты сканирования по умолчанию (пока таблица scanner_ports пуста) и разбор списка портов API."""

from __future__ import annotations

from typing import Any

from core.errors import Invalid

DEFAULT_PORTS: dict[int, bool] = {
    21: True,
    22: True,
    23: False,
    53: True,
    80: True,
    88: False,
    123: False,
    135: False,
    139: False,
    389: False,
    443: True,
    445: False,
    3389: True,
    8080: True,
    8443: True,
    8888: False,
}

PORTS_ERROR = "Допустимы уникальные порты 1..65535 и булевы флаги"


def parse_port_pairs(value: Any) -> dict[int, bool]:
    """Список пар [порт, включён] из API в словарь того же порядка; неверное значение - Invalid."""
    if not isinstance(value, (list, tuple)):
        raise Invalid("Порты: ожидается список пар [порт, включён]")
    ports: dict[int, bool] = {}
    for pair in value:
        if not isinstance(pair, (list, tuple)) or len(pair) != 2:
            raise Invalid(PORTS_ERROR)
        port, enabled = pair
        if type(port) is not int or not 1 <= port <= 65535 or type(enabled) is not bool or port in ports:
            raise Invalid(PORTS_ERROR)
        ports[port] = enabled
    return ports
