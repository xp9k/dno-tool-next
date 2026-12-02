"""Получение миниатюр экранов: выбор источника, кэш кадров, владение сеансами.

Источник (VNC или Veyon) задаёт хост (`thumbnail_backend`) или общая настройка; подмены
источника при ошибке нет. Сеанс источника определяется ключом без секретов (источник,
адрес, порт, хэш пароля). Потребители (подписки клиентов) владеют сеансами: сеанс
закрывается в фоне, когда его не держит ни одна подписка. Одновременно к одному
источнику идёт один захват, параллельный запрос получает свежий кадр из кэша или BUSY.
"""

from __future__ import annotations

import hashlib
import logging
import threading
from core.context import CtxThread
import time
from collections import OrderedDict
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass, field, replace
from types import SimpleNamespace
from typing import Any

from core.storage.secret_fields import reveal_vnc_password
from core.thumbnails.config import ThumbnailConfig, load_thumbnail_config
from core.thumbnails.types import ThumbnailBackend, ThumbnailRequest, ThumbnailResult, ThumbnailStatus
from core.thumbnails.vnc import VncBackend
from core.services.pools import TrackedThreadPoolExecutor

log = logging.getLogger(__name__)

DEFAULT_VNC_PORT = 5900
DEFAULT_VEYON_SERVER_PORT = 11100


@dataclass(frozen=True)
class RemoteSettings:
    """Нужное миниатюрам из разделов `vnc` и `veyon` настроек."""

    vnc_port: int = DEFAULT_VNC_PORT
    vnc_password: str = field(default="", repr=False)
    server_port: int = DEFAULT_VEYON_SERVER_PORT
    webapi_url: str = "http://localhost:11080/api/v1/"
    key_name: str = "teacher"
    transport: str = "native"


def load_remote_settings(data: Any) -> RemoteSettings:
    if not isinstance(data, dict):
        return RemoteSettings()
    veyon = data.get("veyon") if isinstance(data.get("veyon"), dict) else {}
    vnc = data.get("vnc") if isinstance(data.get("vnc"), dict) else {}
    defaults = RemoteSettings()

    def port(section: dict, key: str, default: int) -> int:
        value = section.get(key, default)
        return value if type(value) is int and 1 <= value <= 65535 else default

    def text(key: str, default: str) -> str:
        value = veyon.get(key, default)
        return value if isinstance(value, str) else default

    return RemoteSettings(
        vnc_port=port(vnc, "port", defaults.vnc_port),
        vnc_password=reveal_vnc_password(data),
        server_port=port(veyon, "server_port", defaults.server_port),
        webapi_url=text("webapi_url", defaults.webapi_url),
        key_name=text("key_name", defaults.key_name),
        transport=transport if (transport := veyon.get("transport")) in ("native", "webapi", "cli") else "native",
    )


class PendingBackend:
    """Источник без реализации: честный отказ без попыток подключения."""

    def __init__(self, name: str) -> None:
        self._name = name

    def capture(self, device: object, request: ThumbnailRequest) -> ThumbnailResult:
        return ThumbnailResult(backend=self._name, status=ThumbnailStatus.UNSUPPORTED,
                               error_code="backend_unavailable", config_version=request.config_version)

    def release(self, session_key: tuple) -> None:
        pass

    def close_idle_sessions(self, now: float) -> None:
        pass

    def get_metrics(self) -> dict:
        return {}

    def shutdown(self) -> None:
        pass

    def is_available(self) -> bool:
        return False


@dataclass
class _Usage:
    last_request: float
    devices: set[str] = field(default_factory=set)


class ThumbnailService:
    def __init__(self, backends: dict[str, ThumbnailBackend] | None = None) -> None:
        # Без источников (модульные тесты) Veyon честно отказывает; ядро передаёт настоящий.
        self._backends: dict[str, ThumbnailBackend] = backends or {
            "vnc": VncBackend(),
            "veyon": PendingBackend("veyon"),
        }
        self._lock = threading.RLock()
        self._config = ThumbnailConfig()
        self._remote = RemoteSettings()
        self._inflight: set[tuple] = set()
        self._sessions: dict[tuple, _Usage] = {}
        self._device_sessions: dict[str, tuple] = {}
        self._subscriptions: dict[tuple[str, str], float] = {}
        self._cache: OrderedDict[tuple, tuple[ThumbnailResult, float]] = OrderedDict()
        self._cache_bytes = 0
        self._metrics = {"captures": 0, "cache_hits": 0, "busy": 0, "evictions": 0}
        self._errors: dict[str, int] = {}
        self._stop = threading.Event()
        self._cleanup = TrackedThreadPoolExecutor(max_workers=2, thread_name_prefix="thumbnail-release",
                                                  label="Освобождение миниатюр")
        self._closing: set[tuple] = set()
        self._applied_policy: tuple | None = None
        self._sweeper: threading.Thread | None = None

    # --- Настройки ------------------------------------------------------------

    def configure(self, document: Any) -> None:
        """Применить настройки из документа settings.json (без перезапуска захватов)."""
        config = load_thumbnail_config(document)
        remote = load_remote_settings(document)
        with self._lock:
            self._config, self._remote = config, remote
        self._apply_resource_policy()
        self.close_idle_sessions()

    @property
    def config(self) -> ThumbnailConfig:
        with self._lock:
            return self._config

    def effective_backend(self, host: dict[str, Any]) -> str:
        backend = host.get("thumbnail_backend")
        return backend if backend in self._backends else self.config.backend

    def backend_available(self, name: str) -> bool:
        backend = self._backends.get(name)
        return bool(backend and backend.is_available())

    def is_available(self, hosts: list[dict[str, Any]] | None = None) -> bool:
        """Готовность выбранных источников (не проверка каждого сервера)."""
        sources = {self.config.backend} | {self.effective_backend(h) for h in hosts or []}
        return any(self._backends[s].is_available() for s in sources if s in self._backends)

    # --- Захват ---------------------------------------------------------------

    def _snapshot(self, host: dict[str, Any]) -> tuple[ThumbnailConfig, tuple, str]:
        with self._lock:
            config, remote = self._config, self._remote
        backend = self.effective_backend(host)
        if backend == "vnc":
            port = host.get("vnc_port") or remote.vnc_port or DEFAULT_VNC_PORT
            password = remote.vnc_password
            credentials = password
        else:
            port, password = remote.server_port, ""
            # Способ связи в ключе: его смена закрывает сеансы прежнего способа.
            credentials = f"{remote.transport}\0{remote.webapi_url}\0{remote.key_name}"
        digest = hashlib.sha256(credentials.encode("utf-8")).digest()
        key = (backend, str(host.get("host") or ""), int(port), digest)
        return config, key, password

    def get_thumbnail(self, host: dict[str, Any], width: int, height: int, *, online: bool,
                      consumer: str) -> ThumbnailResult:
        """Захватить кадр выбранного источника; подмены источника нет."""
        config, key, password = self._snapshot(host)
        backend, address, port = key[:3]
        iid = str(host.get("iid") or "")
        if self._stop.is_set():
            return ThumbnailResult(backend=backend, status=ThumbnailStatus.CANCELLED)
        if config.require_online and not online:
            with self._lock:
                self._invalidate_cached_endpoint(key)
            return ThumbnailResult(backend=backend, status=ThumbnailStatus.OFFLINE)
        now = time.monotonic()
        endpoint = key[:3]
        with self._lock:
            old_key = self._device_sessions.get(iid)
            if old_key is not None and old_key != key:
                old_usage = self._sessions.get(old_key)
                if old_usage is not None:
                    old_usage.devices.discard(iid)
                self._queue_release(old_key)
            if key not in self._sessions and len(self._sessions) >= config.resources.max_session_records:
                return ThumbnailResult(backend=backend, status=ThumbnailStatus.BUSY, error_code="session_limit")
            self._device_sessions[iid] = key
            usage = self._sessions.setdefault(key, _Usage(now))
            usage.last_request = now
            usage.devices.add(iid)
            self._subscriptions[(iid, consumer)] = now
            request = ThumbnailRequest(width, height, config.format, config.quality, config.compression,
                                       backend, address, port, password, key, 0, config.interval_sec)
            image_key = (key, request.image_key)
            cached = self._cached(image_key, config.interval_sec, now)
            busy = endpoint in self._inflight or key in self._closing
            if busy:
                self._metrics["busy"] += 1
            entry = self._cache.get(image_key)
            # Кадр младше 0,5 с отдаётся второму потребителю без нового захвата.
            if cached is not None and (busy or (entry is not None and now - entry[1] < 0.5)):
                self._metrics["cache_hits"] += 1
                return replace(cached, from_cache=True)
            if busy:
                return ThumbnailResult(backend=backend, status=ThumbnailStatus.BUSY)
            self._inflight.add(endpoint)
            self._start_sweeper()
        try:
            try:
                result = self._backends[backend].capture(SimpleNamespace(**host), request)
            except Exception:  # noqa: BLE001 - ошибка источника без секретов в журнале
                log.warning("Миниатюра: сбой захвата iid=%s источник=%s", iid, backend, exc_info=True)
                result = ThumbnailResult(backend=backend, error_code="internal_error")
            result = replace(result, backend=backend)
            if result.status != ThumbnailStatus.OK:
                result = replace(result, data=None, mime=None, from_cache=False)
            with self._lock:
                if result.status not in (ThumbnailStatus.OK, ThumbnailStatus.BUSY, ThumbnailStatus.CANCELLED):
                    self._invalidate_cached_endpoint(key)
                if self._stop.is_set():
                    return ThumbnailResult(backend=backend, status=ThumbnailStatus.CANCELLED)
                if result.data is not None and result.status == ThumbnailStatus.OK:
                    result = replace(result, frame_time=result.frame_time or time.monotonic())
                    self._store(image_key, result)
                    self._metrics["captures"] += 1
                elif result.status not in (ThumbnailStatus.BUSY, ThumbnailStatus.CANCELLED):
                    self._errors[result.status.value] = self._errors.get(result.status.value, 0) + 1
                return result
        finally:
            with self._lock:
                self._inflight.discard(endpoint)
                self._queue_release(key)

    # --- Кэш ------------------------------------------------------------------

    def _invalidate_cached_endpoint(self, key: tuple) -> None:
        for image_key in [item for item in self._cache if item[0] == key]:
            entry = self._cache.pop(image_key)
            self._cache_bytes -= len(entry[0].data or b"")

    def _cached(self, image_key: tuple, interval: int, now: float) -> ThumbnailResult | None:
        entry = self._cache.get(image_key)
        if entry is None or now - entry[1] > max(5, 2 * interval):
            return None
        self._cache.move_to_end(image_key)
        return entry[0]

    def _store(self, image_key: tuple, result: ThumbnailResult) -> None:
        old = self._cache.pop(image_key, None)
        if old:
            self._cache_bytes -= len(old[0].data or b"")
        self._cache[image_key] = (result, time.monotonic())
        self._cache_bytes += len(result.data or b"")
        self._trim_cache_locked()

    def _trim_cache_locked(self) -> None:
        resources = self._config.resources
        while self._cache and (self._cache_bytes > resources.cache_bytes
                               or len(self._cache) > resources.cache_entries):
            _, entry = self._cache.popitem(last=False)
            self._cache_bytes -= len(entry[0].data or b"")
            self._metrics["evictions"] += 1

    # --- Владение сеансами ----------------------------------------------------

    def release(self, iid: str, consumer: str) -> None:
        """Снять только этого потребителя; закрытие сеанса - в фоне, если он не нужен."""
        with self._lock:
            self._subscriptions.pop((iid, consumer), None)
            key = self._device_sessions.get(iid)
            if key is not None:
                self._queue_release(key)

    def release_consumer(self, consumer: str) -> None:
        with self._lock:
            iids = [iid for iid, owner in self._subscriptions if owner == consumer]
        for iid in iids:
            self.release(iid, consumer)

    def _unused(self, key: tuple) -> bool:
        usage = self._sessions.get(key)
        if usage is None or key[:3] in self._inflight:
            return False
        return not any(iid in usage.devices for iid, _ in self._subscriptions)

    def _queue_release(self, key: tuple) -> None:
        if key in self._closing or not self._unused(key):
            return
        self._closing.add(key)

        def close() -> None:
            try:
                with self._lock:
                    if not self._unused(key):
                        return
                    self._sessions.pop(key, None)
                    self._invalidate_cached_endpoint(key)
                self._backends[key[0]].release(key)
            finally:
                with self._lock:
                    self._closing.discard(key)

        try:
            self._cleanup.submit(close, metadata={"type": "thumbnail_release"})
        except RuntimeError:
            self._closing.discard(key)

    def _start_sweeper(self) -> None:
        if self._sweeper is None:
            self._sweeper = CtxThread(target=self._sweep_loop, name="thumbnail-idle", daemon=True)
            self._sweeper.start()

    def _sweep_loop(self) -> None:
        while not self._stop.wait(15):
            self.close_idle_sessions()

    def close_idle_sessions(self, now: float | None = None) -> None:
        now = time.monotonic() if now is None else now
        ttl = max(90, 3 * self.config.interval_sec)
        with self._lock:
            # Подписка обновляется каждым захватом; давно не обновлённая (веб-сервер
            # без закрытия страницы, хост ушёл из сети) больше не держит сеанс.
            for subscription, seen in list(self._subscriptions.items()):
                if now - seen > ttl:
                    del self._subscriptions[subscription]
            for key, usage in list(self._sessions.items()):
                if now - usage.last_request > ttl or self._unused(key):
                    self._queue_release(key)
            active = {iid for usage in self._sessions.values() for iid in usage.devices}
            active.update(iid for iid, _ in self._subscriptions)
            for iid in list(self._device_sessions):
                if iid not in active:
                    self._device_sessions.pop(iid, None)
        for backend in self._backends.values():
            try:
                backend.close_idle_sessions(now)
            except Exception:  # noqa: BLE001 - сбой источника не останавливает очистку
                log.debug("Миниатюры: сбой очистки сеансов источника", exc_info=True)

    def _apply_resource_policy(self) -> None:
        """Применить лимиты ресурсов к кэшу и источникам без перезапуска захватов."""
        with self._lock:
            config = self._config
            resources = config.resources
            policy = (resources, config.vnc, config.veyon)
            if self._applied_policy == policy:
                return
            self._trim_cache_locked()
            ordered = sorted(self._sessions.items(), key=lambda item: item[1].last_request)
            for key, _usage in ordered[resources.max_session_records:]:
                self._queue_release(key)
            self._applied_policy = policy
        for name, backend in self._backends.items():
            apply_policy = getattr(backend, "configure", None)
            if callable(apply_policy):
                # У каждого источника свои лимиты подключений (`thumbnails.vnc`, `thumbnails.veyon`).
                limits = config.connection(name)
                apply_policy(
                    max_sessions=limits.max_sessions,
                    max_memory_bytes=limits.memory_budget_bytes,
                    capture_timeout=limits.capture_timeout_sec,
                    poll_timeout=limits.poll_timeout_sec,
                    auth_backoff=limits.auth_backoff_sec,
                    max_image_variants=limits.max_image_variants,
                    max_screen_pixels=limits.max_screen_pixels,
                    max_thumbnail_dimension=resources.max_thumbnail_dimension,
                )

    def get_metrics(self) -> dict[str, Any]:
        with self._lock:
            resources = self._config.resources
            over_budget = len(self._sessions) > resources.max_session_records
            metrics: dict[str, Any] = dict(
                self._metrics,
                sessions=len(self._sessions),
                captures_active=len(self._inflight),
                subscriptions=len(self._subscriptions),
                cache_bytes=self._cache_bytes,
                cache_entries=len(self._cache),
                cache_bytes_limit=resources.cache_bytes,
                cache_entries_limit=resources.cache_entries,
                max_session_records=resources.max_session_records,
                over_budget=over_budget,
                allocations_blocked=over_budget,
                errors=dict(self._errors),
            )
        metrics["backends"] = {name: backend.get_metrics() for name, backend in self._backends.items()}
        return metrics

    def shutdown(self) -> None:
        with self._lock:
            if self._stop.is_set():
                return
            self._stop.set()
        if self._sweeper is not None:
            self._sweeper.join(timeout=1)
        self._cleanup.shutdown(wait=False, cancel_futures=True)
        for backend in self._backends.values():
            backend.shutdown()
        with self._lock:
            self._subscriptions.clear()
            self._cache.clear()
            self._cache_bytes = 0
