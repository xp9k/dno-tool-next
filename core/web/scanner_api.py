"""Сканер хостов в браузере: тот же движок, что у окна сканера, итоги потоком SSE."""

from __future__ import annotations

import asyncio
import ipaddress
import json
import queue
import threading
from core.context import CtxThread
import time
from collections.abc import AsyncIterator, Callable
from dataclasses import asdict
from typing import Any, Literal

from fastapi import Depends, FastAPI, HTTPException, Request
from fastapi.responses import StreamingResponse
from pydantic import BaseModel, ConfigDict, Field, field_validator
from starlette.concurrency import run_in_threadpool

from core.scanner.device_classifier import device_type_icon_key, scanner_state_icon_key
from core.scanner.engine import ScannerEngine
from core.scanner.scanner_range import ScannerAddressRange
from core.web.auth import Session

HISTORY_TTL_SEC = 1800
HISTORY_LIMIT = 16


class DiscoveryRequest(BaseModel):
    """Параметры соответствуют переключателям окна сканера."""

    model_config = ConfigDict(extra="forbid", strict=True)
    target: str = Field(min_length=1, max_length=100)
    mode: Literal["icmp", "tcp", "icmp_tcp"] = "icmp"
    ports: list[int] = Field(default_factory=lambda: [22, 80, 443], max_length=256)
    threads: int = Field(default=32, ge=1, le=128)
    timeout: float = Field(default=1.0, ge=0.1, le=10, allow_inf_nan=False)
    ping_backend: Literal["system", "icmplib"] = "system"
    resolve_names: bool = True
    resolve_mac: bool = True
    classify_enabled: bool = True
    use_port_signatures: bool = True
    udp_probes: bool = True

    @field_validator("target")
    @classmethod
    def target_range(cls, value: str) -> str:
        """Те же диапазоны IPv4 и тот же предел, что в окне сканера."""
        ScannerAddressRange(value)
        return value.strip()

    @field_validator("ports")
    @classmethod
    def port_range(cls, value: list[int]) -> list[int]:
        """Номера TCP-портов без неявного приведения."""
        if any(not 1 <= port <= 65535 for port in value):
            raise ValueError("Порты должны быть от 1 до 65535")
        return list(dict.fromkeys(value))


class ImportRequest(BaseModel):
    """Импортировать только итоги собственного завершённого сканирования."""

    model_config = ConfigDict(extra="forbid", strict=True)
    scan_id: str = Field(max_length=64)
    hosts: list[str] = Field(min_length=1, max_length=4096)
    folder: str = Field(default="Сканер", min_length=1, max_length=128)


def _event(kind: str, data: dict[str, Any]) -> str:
    return f"event: {kind}\ndata: {json.dumps(data, ensure_ascii=False)}\n\n"


def install_scanner_routes(app: FastAPI, runtime: Any, current_session: Callable[..., Session]) -> Callable[[], None]:
    """Подключить сканер; возвращает отмену запусков браузера при остановке сервера."""
    lock = threading.Lock()
    active: dict[str, ScannerEngine] = {}
    history: dict[str, tuple[str, float, dict[str, Any]]] = {}

    def shutdown() -> None:
        """Отменить сетевые операции; потоки движка завершаются сами."""
        with lock:
            for engine in active.values():
                engine.abort()
            history.clear()

    @app.get("/api/tools/scanner/config")
    def defaults(user: Session = Depends(current_session)) -> dict[str, Any]:
        """Настройки сканера и фактический сетевой интерфейс сервера."""
        from core.scanner.netinfo import default_ipv4_interface
        from core.scanner.scanner_icmp import check_icmplib

        settings = runtime.settings_store.scanner_settings()
        interface = default_ipv4_interface()
        network = interface.network if interface is not None else None
        if interface is not None and network is not None and network.prefixlen == 32:
            # Интерфейс VPN /32 не ограничивает поиск одним адресом.
            network = ipaddress.IPv4Network(f"{interface.ip}/24", strict=False)
        availability = check_icmplib()
        return {
            "ports": {str(port): bool(enabled) for port, enabled in settings["ports"]},
            "threads": settings["thread_count"],
            "timeout": settings["ping_timeout_ms"] / 1000,
            "ping_backend": settings["ping_backend"],
            "icmplib_available": availability.available,
            "icmplib_reason": availability.reason,
            "interface": str(interface) if interface is not None else None,
            "network": str(network) if network is not None else None,
            "max_addresses": 65536,
        }

    @app.post("/api/tools/scanner/run")
    async def run(payload: DiscoveryRequest, request: Request,
                  user: Session = Depends(current_session)) -> StreamingResponse:
        """Фазы и итоги общего движка браузеру, с обратным давлением."""
        if payload.mode != "icmp" and not payload.ports:
            raise HTTPException(400, "Выберите хотя бы один TCP-порт")
        engine = ScannerEngine(
            ScannerAddressRange(payload.target),
            icmp=payload.mode != "tcp",
            combined=payload.mode == "icmp_tcp",
            resolve_mac=payload.resolve_mac,
            resolve_names=payload.resolve_names,
            max_workers=payload.threads,
            classify_enabled=payload.classify_enabled,
            use_port_signatures=payload.use_port_signatures,
            udp_probes=payload.udp_probes,
            ping_backend=payload.ping_backend,
            port_timeout=payload.timeout,
            ping_timeout_ms=round(payload.timeout * 1000),
        )
        # Порты в порядке запроса, а не по возрастанию.
        engine.enabled_ports = tuple(payload.ports)
        messages: queue.Queue[tuple[str, dict[str, Any]]] = queue.Queue(maxsize=256)
        results: dict[str, Any] = {}
        stopped = threading.Event()

        def emit(kind: str, value: dict[str, Any]) -> None:
            while not engine.is_aborting:
                try:
                    messages.put((kind, value), timeout=0.05)
                    return
                except queue.Full:
                    continue

        def result(value: Any) -> None:
            data = asdict(value)
            data["icon_key"] = scanner_state_icon_key(value.online, value.state, value.device_type)
            data["type_icon_key"] = device_type_icon_key(value.device_type)
            results[value.host] = data
            emit("host", data)

        engine.result_ready.connect(result)
        engine.phase.connect(lambda phase, done, total, found: emit(
            "phase", {"phase": phase, "done": done, "total": total, "found": found}))
        with lock:
            if active:
                raise HTTPException(409, "Веб-сканер ещё выполняет предыдущий запуск")
            active[engine.scan_id] = engine

        def coordinate() -> None:
            try:
                engine.execute()
            finally:
                with lock:
                    active.pop(engine.scan_id, None)
                    expired = [key for key, value in history.items()
                               if time.monotonic() - value[1] > HISTORY_TTL_SEC or value[0] == user.owner]
                    for key in expired:
                        history.pop(key, None)
                    history[engine.scan_id] = (user.owner, time.monotonic(), results)
                    while len(history) > HISTORY_LIMIT:
                        history.pop(next(iter(history)))
                stopped.set()

        CtxThread(target=coordinate, name="web-scanner-coordinator", daemon=True).start()

        async def events() -> AsyncIterator[str]:
            try:
                yield _event("start", {"scan_id": engine.scan_id, "total": len(engine.ips)})
                while not stopped.is_set() or not messages.empty():
                    if await request.is_disconnected():
                        return
                    try:
                        kind, data = messages.get_nowait()
                    except queue.Empty:
                        await asyncio.sleep(0.03)
                        continue
                    yield _event(kind, data)
                yield _event("done", {"scan_id": engine.scan_id, "status": engine.outcome, "error": engine.failure})
            finally:
                engine.abort()

        return StreamingResponse(events(), media_type="text/event-stream",
                                 headers={"Cache-Control": "no-store", "X-Accel-Buffering": "no"})

    @app.post("/api/tools/scanner/import")
    async def import_hosts(payload: ImportRequest, user: Session = Depends(current_session)) -> dict[str, Any]:
        """Добавить отмеченные хосты в папку; хост с тем же адресом не добавляется и не переносится."""
        with lock:
            record = history.get(payload.scan_id)
            if record is None or record[0] != user.owner or time.monotonic() - record[1] > HISTORY_TTL_SEC:
                raise HTTPException(404, "Результаты сканирования истекли или недоступны")
            selected = [record[2].get(host) for host in dict.fromkeys(payload.hosts)]
        if any(item is None or not item["online"] for item in selected):
            raise HTTPException(400, "Импортировать можно только найденные хосты этого сканирования")
        folder = payload.folder.strip() or "Сканер"
        fresh: list[dict[str, Any]] = []
        for item in selected:
            host = str(ipaddress.IPv4Address(item["host"]))
            data: dict[str, Any] = {"name": item["hostname"] or host, "host": host}
            if item["mac_address"]:
                data["mac_address"] = item["mac_address"]
            fresh.append(data)
        errors: list[dict[str, str]] = []
        devices: list[dict[str, str]] = []
        existing: list[dict[str, str]] = []
        try:
            _revision, created, existing = await run_in_threadpool(runtime.store.add_hosts_to_folder, folder, fresh)
            devices = [{"iid": host["iid"], "host": host["host"]} for host in created]
        except Exception as error:  # noqa: BLE001 - причина уходит браузеру
            message = str(getattr(error, "message", error))
            errors = [{"host": data["host"], "message": message} for data in fresh]
        added, skipped = len(devices), len(existing)
        message = f"Добавлено в папку «{folder}»: {added}. Уже существуют: {skipped}"
        if skipped:
            message += ". Повторные хосты не добавляются и не переносятся"
        if errors:
            message += f". Ошибок: {len(errors)}. " + "; ".join(
                f"{item['host']}: {item['message']}" for item in errors[:5])
        return {"added": added, "skipped": skipped, "errors": errors, "devices": devices, "existing": existing,
                "folder": folder, "message": message}

    return shutdown
