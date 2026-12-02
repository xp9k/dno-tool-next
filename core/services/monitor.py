"""Мониторинг ресурсов ядра: пулы и задачи, миниатюры, процесс Veyon.

Снимок для окна «Мониторинг ресурсов» (`GET /monitor`). Сведения о процессе
veyon-service (psutil, veyon-cli) собираются в фоне не чаще раза в 5 секунд,
снимок не ждёт их.
"""

from __future__ import annotations

import logging
import sys
import threading
from core.context import CtxThread
import time
import urllib.parse
from typing import Any, Callable

from core.services.pools import pools_snapshot

log = logging.getLogger(__name__)

VEYON_STATS_INTERVAL = 5.0


def find_service_process() -> Any:
    """Процесс veyon-service или None."""
    try:
        import psutil
    except ImportError:
        return None
    name = "veyon-service.exe" if sys.platform == "win32" else "veyon-service"
    try:
        for process in psutil.process_iter(["name"]):
            if (process.info["name"] or "").lower() == name:
                return process
    except psutil.Error:
        pass
    return None


def webapi_server_stats(webapi_url: str) -> dict[str, Any]:
    """Память и потоки veyon-service, TCP-подключения к порту WebAPI (None - нет данных)."""
    import psutil

    stats: dict[str, Any] = {"pid": None, "rss_mb": None, "commit_mb": None, "threads": None, "handles": None,
                             "webapi_established": None, "webapi_close_wait": None}
    process = find_service_process()
    if process is not None:
        stats["pid"] = process.pid
        try:
            memory = process.memory_info()
            stats["rss_mb"] = round(memory.rss / (1024 * 1024), 1)
            stats["commit_mb"] = round(getattr(memory, "private", memory.rss) / (1024 * 1024), 1)
        except psutil.Error:
            pass
        try:
            stats["threads"] = process.num_threads()
        except psutil.Error:
            pass
        try:
            stats["handles"] = process.num_handles()
        except (AttributeError, psutil.Error):
            pass
    try:
        port = urllib.parse.urlparse(webapi_url).port or 80
    except ValueError:
        port = 80
    established = close_wait = 0
    try:
        for connection in psutil.net_connections(kind="tcp"):
            local = getattr(connection, "laddr", None)
            if not local or local.port != port:
                continue
            if connection.status == psutil.CONN_ESTABLISHED:
                established += 1
            elif connection.status == psutil.CONN_CLOSE_WAIT:
                close_wait += 1
    except (psutil.Error, PermissionError, OSError):
        # На части систем net_connections требует повышенных прав.
        pass
    else:
        stats["webapi_established"] = established
        stats["webapi_close_wait"] = close_wait
    return stats


class ResourceMonitor:
    def __init__(self, thumbnails: Callable[[], Any], scheduler: Callable[[], Any], veyon: Any, admin: Any,
                 settings_store: Any, hosts: Callable[[], list], owner: str | None = None) -> None:
        # Владелец пулов (runtime): монитор пользователя службы показывает только его пулы.
        self._owner = owner
        self._thumbnails = thumbnails
        self._scheduler = scheduler
        self._veyon = veyon
        self._admin = admin
        self._settings = settings_store
        self._hosts = hosts
        self._lock = threading.Lock()
        self._veyon_stats: dict[str, Any] = {}
        self._veyon_stats_at = -float("inf")
        self._veyon_pending = False

    def thumbnail_sources(self) -> list[str]:
        """Источники миниатюр: общая настройка и явные переопределения локальных хостов."""
        document = self._settings.document()
        section = document.get("thumbnails") if isinstance(document.get("thumbnails"), dict) else {}
        sources = {section.get("backend") if section.get("backend") in ("vnc", "veyon") else "veyon"}
        for host in self._hosts():
            backend = host.get("thumbnail_backend") if isinstance(host, dict) else None
            if backend in ("vnc", "veyon"):
                sources.add(backend)
        return sorted(sources)

    def _collect_veyon(self) -> None:
        result: dict[str, Any] = {"status": "unknown", "stats": {}}
        try:
            result["status"] = self._veyon.get_service_status() if self._veyon.is_cli_available() else "cli_missing"
            result["stats"] = webapi_server_stats(str(self._settings.veyon_settings().get("webapi_url") or ""))
            if result["status"] != "cli_missing":
                result["limit"] = self._admin.get_webapi_connection_limit()
        except Exception:  # noqa: BLE001 - сбой диагностики не останавливает монитор
            log.debug("Монитор: сведения Veyon недоступны", exc_info=True)
        with self._lock:
            self._veyon_stats = result
            self._veyon_stats_at = time.monotonic()
            self._veyon_pending = False

    def invalidate_veyon(self) -> None:
        """После перезапуска службы сведения собираются заново при следующем снимке."""
        with self._lock:
            self._veyon_stats_at = -float("inf")

    def snapshot(self) -> dict[str, Any]:
        thumbnails = self._thumbnails()
        metrics: dict[str, Any] = {}
        if thumbnails is not None:
            try:
                metrics = thumbnails.get_metrics()
                scheduler = self._scheduler()
                metrics["active_timers"] = len(scheduler._timers) if scheduler is not None else 0
            except Exception:  # noqa: BLE001 - сбой источника не останавливает монитор
                log.debug("Монитор: метрики миниатюр недоступны", exc_info=True)
                metrics = {}
        sources = self.thumbnail_sources()
        connections = None
        relevant = "veyon" in sources
        try:
            connections = int(self._veyon.get_metrics().get("sessions", 0))
            transport = self._settings.veyon_settings().get("transport")
            relevant = relevant or connections > 0 or (transport == "webapi" and self._veyon.is_cli_available())
        except Exception:  # noqa: BLE001 - диагностика сервисов независима
            log.debug("Монитор: Veyon недоступен", exc_info=True)
        start = False
        with self._lock:
            if relevant and not self._veyon_pending and time.monotonic() - self._veyon_stats_at >= VEYON_STATS_INTERVAL:
                self._veyon_pending = start = True
            veyon_stats = dict(self._veyon_stats)
        if start:
            CtxThread(target=self._collect_veyon, name="monitor-veyon", daemon=True).start()
        return {
            **pools_snapshot(self._owner),
            "thumbnails": metrics,
            "thumbnail_sources": sources,
            "veyon": {"relevant": relevant, "connections": connections, **veyon_stats},
        }
