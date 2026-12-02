"""Сканирование сети по запросу клиента: запуск, отмена, итоги порциями событиями.

Одновременно идёт один скан (у движка общий пул ровно на N потоков). Итоги хостов
движок складывает в ограниченную очередь; поток доставки забирает их порциями и
отправляет событием `scan.results` клиенту, запустившему скан, ход этапов - событием
`scan.phase`, завершение - `scan.finished` (успех, отмена или ошибка, счётчики проб).
"""

from __future__ import annotations

import logging
import threading
from core.context import CtxThread
import time
from typing import Any, Callable

from core.errors import Busy, Invalid
from core.scanner.device_classifier import scanner_state_icon_key
from core.scanner.engine import ScannerEngine, shutdown_scanner_pools
from core.scanner.ports import parse_port_pairs
from core.scanner.scanner_range import ScannerAddressRange
from core.scanner.scanner_types import HostScanResult, ScanOutcome

log = logging.getLogger(__name__)

RESULTS_EVENT = "scan.results"
PHASE_EVENT = "scan.phase"
FINISHED_EVENT = "scan.finished"
BATCH_LIMIT = 64
BATCH_INTERVAL = 0.05


def result_to_dict(result: HostScanResult) -> dict[str, Any]:
    return {
        "host": result.host,
        "hostname": result.hostname,
        "online": result.online,
        "ports": list(result.ports),
        "mac_address": result.mac_address,
        "device_type": result.device_type,
        "type_reason": result.type_reason,
        "state": result.state,
        "icon": scanner_state_icon_key(result.online, result.state, result.device_type),
        "probes": [{"protocol": p.protocol, "port": p.port, "state": p.state} for p in result.probes],
    }


class _Scan:
    def __init__(self, client_id: str, engine: ScannerEngine) -> None:
        self.client_id = client_id
        self.engine = engine
        self.done = threading.Event()
        # Доставка итогов закончена и пул освобождён: только тогда можно начать новый скан.
        self.delivered = threading.Event()
        self.outcome: ScanOutcome | None = None
        # Последние значения этапов: итог скана («Сканировано», «Найдено») не зависит от
        # того, дошли ли до клиента промежуточные события этапов.
        self.scanned = 0
        self.found = 0

    def on_phase(self, name: str, done: int, found: int) -> None:
        if name == "ping":
            self.scanned = done
        self.found = found


class ScanService:
    def __init__(self, hub: Any, settings: Callable[[], dict[str, Any]]) -> None:
        self._hub = hub
        self._settings = settings
        self._lock = threading.Lock()
        self._scan: _Scan | None = None
        self._stopped = False

    def active(self) -> dict[str, Any] | None:
        with self._lock:
            scan = self._scan
        if scan is None or scan.delivered.is_set():
            return None
        return {"scan_id": scan.engine.scan_id, "client_id": scan.client_id}

    def start(self, client_id: str, options: dict[str, Any]) -> dict[str, Any]:
        try:
            addresses = ScannerAddressRange(str(options.get("range") or ""))
        except ValueError as error:
            raise Invalid(str(error)) from None
        mode = options.get("mode", "icmp")
        if mode not in ("icmp", "tcp", "combined"):
            raise Invalid("Тип сканирования: icmp, tcp или combined")
        settings = self._settings()
        raw_ports = options.get("ports")
        ports = parse_port_pairs(raw_ports if raw_ports is not None else settings["ports"])
        if mode != "icmp" and not any(ports.values()):
            raise Invalid("Выберите хотя бы один порт.")
        backend = options.get("ping_backend") or settings["ping_backend"]
        if backend not in ("system", "icmplib"):
            raise Invalid("Способ пинга: system или icmplib")
        with self._lock:
            if self._stopped:
                raise Busy("Ядро завершает работу")
            if self._scan is not None and not self._scan.delivered.is_set():
                raise Busy("Другой скан ещё выполняется.")
            classify = bool(options.get("classify", True))
            engine = ScannerEngine(
                addresses,
                icmp=mode in ("icmp", "combined"),
                resolve_mac=bool(options.get("resolve_mac", True)),
                max_workers=int(options.get("threads") or settings["thread_count"]),
                classify_enabled=classify,
                use_port_signatures=bool(options.get("port_signatures", True)) and classify,
                resolve_names=bool(options.get("resolve_names", True)),
                combined=mode == "combined",
                udp_probes=bool(options.get("udp_probes", True)),
                ping_backend=backend,
                ports=ports,
                port_timeout=float(settings["port_scan_timeout"]),
                ping_timeout_ms=int(options.get("ping_timeout_ms") or settings["ping_timeout_ms"]),
            )
            scan = _Scan(client_id, engine)
            self._scan = scan
        engine.enable_buffered_delivery()
        def on_phase(scan_id: str, name: str, done: int, total: int, found: int) -> None:
            scan.on_phase(name, done, found)
            self._hub.publish_volatile(PHASE_EVENT, {"client_id": client_id, "scan_id": scan_id, "name": name,
                                                     "done": done, "total": total, "found": found})

        engine.phase_ready.connect(on_phase)
        engine.outcome_ready.connect(lambda outcome: setattr(scan, "outcome", outcome))
        CtxThread(target=self._run, args=(scan,), name="scanner-coordinator", daemon=True).start()
        CtxThread(target=self._deliver, args=(scan,), name="scanner-delivery", daemon=True).start()
        log.info("Сканер: %s адресов, режим %s", len(addresses), mode)
        return {"scan_id": engine.scan_id, "total": len(addresses)}

    def _run(self, scan: _Scan) -> None:
        try:
            scan.engine.execute()
        except Exception as error:  # noqa: BLE001 - ошибка скана уходит клиенту
            log.exception("Сканер: сбой")
            scan.outcome = ScanOutcome(scan.engine.scan_id, "error", str(error))
        finally:
            scan.done.set()

    def _deliver(self, scan: _Scan) -> None:
        engine = scan.engine
        while True:
            finished = scan.done.is_set()
            batch = engine.take_results(BATCH_LIMIT)
            if batch:
                self._hub.publish(RESULTS_EVENT, {"client_id": scan.client_id, "scan_id": engine.scan_id,
                                                  "items": [result_to_dict(r) for r in batch]})
                continue
            if finished:
                break
            time.sleep(BATCH_INTERVAL)
        outcome = scan.outcome or ScanOutcome(engine.scan_id, "success" if engine.outcome == "running" else engine.outcome,
                                              engine.failure)
        # Потоки пула между сканами не нужны; следующий скан создаст пул заново. Пул
        # гасится до события: на время этого вызова занят замок запуска движка, и скан,
        # начатый клиентом по событию, получил бы отказ «Другой скан ещё выполняется».
        shutdown_scanner_pools()
        scan.delivered.set()
        self._hub.publish(FINISHED_EVENT, {
            "client_id": scan.client_id, "scan_id": engine.scan_id, "status": outcome.status, "error": outcome.error,
            "diagnostics": [list(item) for item in outcome.diagnostics], "scanned": scan.scanned,
            "found": scan.found})

    def cancel(self, scan_id: str) -> bool:
        with self._lock:
            scan = self._scan
        if scan is None or scan.engine.scan_id != scan_id or scan.done.is_set():
            return False
        scan.engine.abort()
        return True

    def cancel_client(self, client_id: str) -> None:
        """Клиент отключился: его скан отменяется."""
        with self._lock:
            scan = self._scan
        if scan is not None and scan.client_id == client_id and not scan.done.is_set():
            scan.engine.abort()

    def stop(self) -> None:
        with self._lock:
            self._stopped = True
            scan = self._scan
        if scan is not None:
            scan.engine.abort()
            scan.done.wait(10)
        shutdown_scanner_pools()
