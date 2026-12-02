"""Карта сети в ядре: сканы окон и персональные трассировки.

События скана идут пачками (`topology.batch` {client_id, scan_id, items}) раз в 50 мс
в порядке обнаружения; элемент - {kind, ...} (status, progress, phase, host, route,
probe, name, device, error, finished). Последний элемент скана - finished, перед ним
phase idle. Трассировка одного хоста - событие `topology.trace` {client_id, trace_id,
host, route}. Сканы и трассировки клиента отменяются с его потоком событий.
"""

from __future__ import annotations

import ipaddress
import logging
import threading
from core.context import CtxThread
from dataclasses import dataclass, field
from typing import Any, Callable
from uuid import uuid4

from core.errors import Conflict, Invalid

log = logging.getLogger(__name__)

BATCH_INTERVAL = 0.05
BATCH_LIMIT = 512


@dataclass
class _Scan:
    client_id: str
    scan_id: str
    engine: Any = None
    items: list = field(default_factory=list)
    lock: threading.Lock = field(default_factory=threading.Lock)
    wake: threading.Event = field(default_factory=threading.Event)
    finished: bool = False


def _networks(value: Any, name: str) -> list:
    if not isinstance(value, list) or not all(isinstance(item, str) for item in value):
        raise Invalid(f"{name} - список строк CIDR")
    result = []
    for item in value:
        try:
            network = ipaddress.ip_network(item.strip(), strict=False)
        except ValueError:
            raise Invalid(f"Некорректная подсеть: {item}") from None
        if network.version != 4:
            raise Invalid(f"Поддерживаются только IPv4-подсети: {item}")
        if network not in result:
            result.append(network)
    return result


class TopologyService:
    def __init__(self, publish: Callable[[str, dict], Any]) -> None:
        self._publish = publish
        self._lock = threading.Lock()
        self._scans: dict[str, _Scan] = {}
        self._traces: dict[str, tuple[str, threading.Event]] = {}

    # --- Сканы ----------------------------------------------------------------------
    def start(self, client_id: str, body: dict[str, Any]) -> dict[str, str]:
        from core.net.topology_engine import TopologyScan

        networks = _networks(body.get("networks"), "networks")
        if not networks:
            raise Invalid("Не найдено корректных IPv4 подсетей.")
        known = _networks(body.get("known_networks", []), "known_networks")
        ports = body.get("tcp_ports", [22, 80, 443])
        if not isinstance(ports, list):
            raise Invalid("tcp_ports - список портов")
        scan_id = str(body.get("scan_id") or "") or uuid4().hex
        with self._lock:
            if any(scan.client_id == client_id and not scan.finished for scan in self._scans.values()):
                raise Conflict("Сканирование уже идёт", 0)
            scan = _Scan(client_id, scan_id)
            scan.engine = TopologyScan(lambda kind, data: self._post(scan, kind, data))
            try:
                scan.engine.start(
                    networks,
                    ping_timeout=body.get("ping_timeout", 700),
                    max_hops=body.get("max_hops", 20),
                    traceroute_timeout=body.get("traceroute_timeout", 5000),
                    ping_workers=body.get("ping_workers", 32),
                    trace_workers=body.get("trace_workers", 8),
                    trace_retries=body.get("trace_retries", 1),
                    scan_found_subnets=bool(body.get("scan_found_subnets", False)),
                    trace_exact_routes=bool(body.get("trace_exact_routes", False)),
                    known_networks=known,
                    discovery_mode=body.get("discovery_mode", "icmp"),
                    tcp_ports=tuple(ports),
                )
            except ValueError as error:
                raise Invalid(str(error)) from None
            self._scans[scan_id] = scan
        CtxThread(target=self._deliver, args=(scan,), name="topology-events", daemon=True).start()
        return {"scan_id": scan_id}

    def cancel(self, scan_id: str) -> bool:
        with self._lock:
            scan = self._scans.get(scan_id)
        if scan is None:
            return False
        scan.engine.stop()
        return True

    def _post(self, scan: _Scan, kind: str, data: dict) -> None:
        with scan.lock:
            if kind == "finished":
                scan.items.append({"kind": "phase", "phase": "idle"})
                scan.items.append({"kind": "finished"})
                scan.finished = True
            else:
                scan.items.append({"kind": kind, **data})
        if kind == "finished":
            scan.wake.set()

    def _deliver(self, scan: _Scan) -> None:
        """Пачки событий скана раз в 50 мс; после finished поток завершается."""
        while True:
            scan.wake.wait(BATCH_INTERVAL)
            scan.wake.clear()
            with scan.lock:
                items, scan.items = scan.items, []
                done = scan.finished
            for start in range(0, len(items), BATCH_LIMIT):
                self._publish("topology.batch", {"client_id": scan.client_id, "scan_id": scan.scan_id,
                                                 "items": items[start:start + BATCH_LIMIT]})
            if done:
                with self._lock:
                    self._scans.pop(scan.scan_id, None)
                return

    # --- Трассировка одного хоста ---------------------------------------------------
    def trace(self, client_id: str, body: dict[str, Any]) -> dict[str, str]:
        from core.net.topology_engine import single_trace, trace_to_dict

        host = str(body.get("host") or "").strip()
        try:
            ipaddress.IPv4Address(host)
        except ValueError:
            raise Invalid("Нужен IPv4-адрес хоста") from None
        values = []
        for key, default, low, high in (("max_hops", 20, 1, 40), ("traceroute_timeout", 5000, 200, 10000),
                                        ("trace_retries", 1, 0, 3)):
            value = body.get(key, default)
            if type(value) is not int or not low <= value <= high:
                raise Invalid("Параметр карты вне допустимого диапазона")
            values.append(value)
        trace_id = str(body.get("trace_id") or "") or uuid4().hex
        cancel = threading.Event()
        with self._lock:
            self._traces[trace_id] = (client_id, cancel)

        def run() -> None:
            try:
                result = single_trace(host, values[0], values[1], values[2], cancel)
                result.run_id = trace_id
                for attempt in result.attempts:
                    attempt.run_id = trace_id
                if not cancel.is_set():
                    self._publish("topology.trace", {"client_id": client_id, "trace_id": trace_id, "host": host,
                                                     "route": trace_to_dict(result)})
            finally:
                with self._lock:
                    self._traces.pop(trace_id, None)

        CtxThread(target=run, name="topology-trace", daemon=True).start()
        return {"trace_id": trace_id}

    def cancel_trace(self, trace_id: str) -> bool:
        with self._lock:
            entry = self._traces.get(trace_id)
        if entry is None:
            return False
        entry[1].set()
        return True

    # --- Завершение -----------------------------------------------------------------
    def cancel_client(self, client_id: str) -> None:
        with self._lock:
            scans = [scan for scan in self._scans.values() if scan.client_id == client_id]
            traces = [cancel for owner, cancel in self._traces.values() if owner == client_id]
        for scan in scans:
            scan.engine.stop()
        for cancel in traces:
            cancel.set()

    def stop(self) -> None:
        with self._lock:
            scans = list(self._scans.values())
            traces = [cancel for _, cancel in self._traces.values()]
        for scan in scans:
            scan.engine.stop()
        for cancel in traces:
            cancel.set()
