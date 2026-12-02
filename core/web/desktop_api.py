"""Инструменты веб-рабочего стола: пинг, монитор ресурсов, служба Veyon, каталог камер."""

from __future__ import annotations

import asyncio
import ipaddress
import logging
import re
import threading
import time
from collections.abc import Callable
from dataclasses import asdict
from typing import Any

from fastapi import Depends, FastAPI, HTTPException
from pydantic import BaseModel, ConfigDict, Field, field_validator
from starlette.concurrency import run_in_threadpool

from core.services.pools import TrackedThreadPoolExecutor, registered_pools, task_label
from core.web.auth import Session

log = logging.getLogger(__name__)


class PingRequest(BaseModel):
    """Одна ICMP-проба; повторением и историей управляет браузер."""

    model_config = ConfigDict(extra="forbid", strict=True)
    target: str = Field(min_length=1, max_length=253)
    timeout: float = Field(default=1.0, ge=0.1, le=3.0, allow_inf_nan=False)

    @field_validator("target")
    @classmethod
    def validate_target(cls, value: str) -> str:
        """Разрешить IPv4 или DNS-имя, исключая параметры системного ping."""
        try:
            return str(ipaddress.IPv4Address(value))
        except ValueError:
            try:
                name = value.encode("idna").decode("ascii").rstrip(".")
            except UnicodeError:
                name = ""
            if (
                not name
                or re.fullmatch(r"[0-9.]+", name)
                or not all(re.fullmatch(r"[A-Za-z0-9](?:[A-Za-z0-9-]{0,61}[A-Za-z0-9])?", part)
                           for part in name.split("."))
            ):
                raise ValueError("Укажите IPv4-адрес или DNS-имя хоста") from None
            return name


class _VeyonMonitor:
    """Показатели Veyon для монитора; опрос veyon-cli не чаще раза в 5 с."""

    INTERVAL_SEC = 5.0

    def __init__(self, runtime: Any) -> None:
        self._runtime = runtime
        self._lock = threading.Lock()
        self._value: dict[str, Any] | None = None
        self._at = -float("inf")

    def snapshot(self) -> dict[str, Any] | None:
        """None, если Veyon на этой машине не используется."""
        service = getattr(self._runtime, "veyon", None)
        if service is None:
            return None
        with self._lock:
            try:
                connections = int(service.get_metrics().get("sessions", 0))
            except Exception:  # noqa: BLE001 - диагностика сервисов независима
                connections = 0
            if not connections and not service.is_cli_available():
                return None
            now = time.monotonic()
            if self._value is None or now - self._at >= self.INTERVAL_SEC:
                self._value = self._collect(service)
                self._at = now
            return {**self._value, "connections": connections}

    def invalidate(self) -> None:
        with self._lock:
            self._value = None

    def _collect(self, service: Any) -> dict[str, Any]:
        from core.elevation import is_running_elevated
        from core.services.monitor import webapi_server_stats

        result: dict[str, Any] = {"status": "unknown", "limit": None, "rss_mb": None, "commit_mb": None,
                                  "webapi_established": None, "webapi_close_wait": None, "can_restart": False}
        try:
            cli = service.is_cli_available()
            result["status"] = service.get_service_status() if cli else "cli_missing"
            url = str(self._runtime.settings_store.veyon_settings().get("webapi_url") or "")
            stats = webapi_server_stats(url)
            for key in ("rss_mb", "commit_mb", "webapi_established", "webapi_close_wait"):
                result[key] = stats.get(key)
            if cli:
                result["limit"] = self._runtime.veyon_admin.get_webapi_connection_limit()
            # Без повышенных прав UAC/pkexec спросил бы на экране сервера, а не в браузере.
            result["can_restart"] = bool(cli and is_running_elevated())
        except Exception:  # noqa: BLE001 - сбой диагностики не останавливает монитор
            log.debug("Веб, монитор: сведения Veyon недоступны", exc_info=True)
        return result


def _resources(thumbnails: Any, started: float, veyon: _VeyonMonitor | None = None) -> dict[str, Any]:
    """Снять показатели сервера, не раскрывая метаданные команд."""
    import psutil

    memory = psutil.virtual_memory()
    process = psutil.Process()
    sources = sorted({*TrackedThreadPoolExecutor.get_all_tracked_pools(), *registered_pools()},
                     key=lambda item: (item.label, id(item)))
    snapshots = []
    for source in sources:
        try:
            snapshots.append(source.get_snapshot())
        except Exception:  # noqa: BLE001 - ошибка одного пула не скрывает другие
            continue
    allowed = {"type", "feature", "backend", "port", "count"}
    tasks = [
        {
            "pool": snapshot.get("stats", {}).get("label", ""),
            "operation": task_label(str(item.get("fn", "?")),
                                    {key: value for key, value in (item.get("metadata") or {}).items()
                                     if key in allowed}),
            "state": item.get("state", ""),
            "duration": item.get("duration", item.get("waiting_time")),
        }
        for snapshot in snapshots
        for item in snapshot.get("tasks", [])
    ]
    metrics: dict[str, Any] = {}
    if thumbnails is not None:
        try:
            metrics = thumbnails.get_metrics()
        except Exception:  # noqa: BLE001 - сбой источника не останавливает монитор
            metrics = {}
    return {
        "timestamp": time.time(),
        "uptime_sec": time.monotonic() - started,
        "cpu_percent": psutil.cpu_percent(interval=0.1),
        "cpu_count": psutil.cpu_count(),
        "memory": {"total": memory.total, "used": memory.used, "percent": memory.percent},
        "process": {"pid": process.pid, "rss": process.memory_info().rss, "threads": process.num_threads()},
        "pools": [snapshot.get("stats", {}) for snapshot in snapshots],
        "tasks": tasks[:256],
        "thumbnails": metrics,
        "veyon": veyon.snapshot() if veyon is not None else None,
    }


def install_desktop_routes(app: FastAPI, runtime: Any, current_session: Callable[..., Session],
                           thread_count: Callable[[], int]) -> Callable[[], None]:
    """Подключить инструменты к службам ядра; возвращает остановку пула."""
    started = time.monotonic()
    veyon_monitor = _VeyonMonitor(runtime)
    veyon_restart = threading.Lock()
    # Пул на network.thread_count потоков; новый лимит - новый пул, начатое дорабатывает в прежнем.
    pools: dict[str, Any] = {"pool": None, "size": 0, "stopped": False}
    pools_lock = threading.Lock()

    def current_pool() -> TrackedThreadPoolExecutor:
        size = max(1, min(64, int(thread_count() or 1)))
        with pools_lock:
            if pools["stopped"]:
                raise RuntimeError("пул остановлен")
            if pools["pool"] is None or pools["size"] != size:
                old = pools["pool"]
                pools["pool"] = TrackedThreadPoolExecutor(max_workers=size, label="Инструменты веба",
                                                          thread_name_prefix="web-tools", source="web")
                pools["size"] = size
                if old is not None:
                    old.shutdown(wait=False)
            return pools["pool"]

    def shutdown() -> None:
        with pools_lock:
            pools["stopped"] = True
            pool, pools["pool"] = pools["pool"], None
        if pool is not None:
            pool.shutdown(wait=False, cancel_futures=True)

    async def in_pool(fn: Callable[..., Any], *args: Any, metadata: dict[str, Any]) -> Any:
        try:
            future = current_pool().submit(fn, *args, metadata={**metadata, "source": "web"})
        except RuntimeError:
            raise HTTPException(503, "Сервер останавливается") from None
        return await asyncio.wrap_future(future)

    @app.post("/api/tools/ping")
    async def ping(payload: PingRequest, user: Session = Depends(current_session)) -> dict[str, Any]:
        """ICMP-проба вне цикла событий; отмена запроса прерывает системный ping."""
        from core.scanner.scanner_icmp import system_probe

        cancelled = threading.Event()
        try:
            result = await in_pool(system_probe, payload.target, round(payload.timeout * 1000), cancelled.is_set,
                                   metadata={"type": "web_ping", "owner": user.owner, "host": payload.target})
            return {**asdict(result), "timestamp": time.time()}
        finally:
            cancelled.set()

    @app.get("/api/tools/resources")
    async def resources(user: Session = Depends(current_session)) -> dict[str, Any]:
        """Живые показатели машины, на которой работает веб-сервер."""
        return await in_pool(_resources, getattr(runtime, "thumbnails", None), started, veyon_monitor,
                             metadata={"type": "web_resources"})

    @app.post("/api/tools/veyon/restart")
    async def restart_veyon(user: Session = Depends(current_session)) -> dict[str, Any]:
        """Перезапустить локальную службу Veyon, только если не нужен запрос прав."""
        from core.elevation import is_running_elevated

        service = getattr(runtime, "veyon", None)
        if service is None or not await run_in_threadpool(service.is_cli_available):
            raise HTTPException(409, "Veyon на этом компьютере не найден")
        if not is_running_elevated():
            raise HTTPException(409, "Приложение запущено без прав администратора. Запрос прав появился бы на "
                                     "экране сервера: перезапустите сервис в самом приложении")
        if not veyon_restart.acquire(blocking=False):
            raise HTTPException(409, "Сервис Veyon уже перезапускается")
        try:
            log.info("Веб: перезапуск сервиса Veyon, пользователь %s", user.owner)
            outcome = await in_pool(runtime.veyon_admin.restart_service, metadata={"type": "web_veyon_restart"})
            service.invalidate_installed_cache()
            veyon_monitor.invalidate()
            monitor = getattr(runtime, "monitor", None)
            if monitor is not None:
                monitor.invalidate_veyon()
        finally:
            veyon_restart.release()
        if not outcome.ok:
            raise HTTPException(500, outcome.error or "Не удалось перезапустить сервис Veyon")
        return {"success": True}

    @app.get("/api/tools/cameras")
    async def camera_list(user: Session = Depends(current_session)) -> dict[str, Any]:
        """Только публичные поля каталога камер."""
        store = getattr(runtime, "camera_store", None)
        if store is None:
            raise HTTPException(503, "Сервис камер недоступен")
        cameras = await run_in_threadpool(store.cameras)
        return {"cameras": [{"iid": camera.identifier, "name": camera.camera_name, "address": camera.address,
                             "cabinet": camera.cabinet, "host": camera.rtsp_host, "endpoint": camera.ip_address}
                            for camera in cameras]}

    return shutdown
