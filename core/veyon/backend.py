"""Источник миниатюр Veyon: прямое соединение RFB или общий пул соединений WebAPI.

Способ выбирает `veyon.transport` службы Veyon: `native` - сеансы RFB с рукопожатием Veyon
(тот же механизм, что у VNC: лимиты, кэш вариантов, уменьшение кадра в ядре), иначе - пул
соединений WebAPI службы. Смена способа меняет ключ сеанса (`ThumbnailService`), старые
сеансы освобождаются как неиспользуемые.
"""

from __future__ import annotations

from typing import Any

from core.thumbnails.rfb import RfbSession
from core.thumbnails.types import ThumbnailRequest, ThumbnailResult, ThumbnailStatus
from core.thumbnails.vnc import VncBackend
from core.veyon.service import VeyonService


class VeyonBackend:
    """Захват выбранным способом; соединения WebAPI общие с функциями и принадлежат службе."""

    def __init__(self, service: VeyonService) -> None:
        self._service = service
        self._native = VncBackend(name="veyon", connector=self._connect)
        self._closed = False

    def _connect(self, client: RfbSession, request: ThumbnailRequest, deadline: float) -> None:
        self._service.native_connect(client, request.host, request.port, deadline)

    def capture(self, device: object, request: ThumbnailRequest) -> ThumbnailResult:
        if self._closed:
            return ThumbnailResult(backend="veyon", status=ThumbnailStatus.CANCELLED,
                                   config_version=request.config_version, error_code="veyon_shutdown")
        if self._service.settings.transport == "native":
            return self._native.capture(device, request)
        return self._service.get_thumbnail_result(request.host, request)

    def release(self, session_key: tuple) -> None:
        """Только запрос закрытия: сеть - в фоне."""
        self._native.release(session_key)
        self._service.release_thumbnail_session(session_key)

    def close_idle_sessions(self, now: float) -> None:
        self._native.close_idle_sessions(now)
        self._service.sweep_idle_connections(now=now)

    def configure(self, **values: Any) -> None:
        """Лимиты сеансов RFB (те же, что у VNC)."""
        self._native.configure(**values)

    def get_metrics(self) -> dict:
        metrics = dict(self._service.get_metrics())
        metrics["native"] = self._native.get_metrics()
        return metrics

    def shutdown(self) -> None:
        # Пул соединений WebAPI закрывает сама служба Veyon при выходе ядра.
        self._closed = True
        self._native.shutdown()

    def is_available(self) -> bool:
        return not self._closed and self._service.is_available()
