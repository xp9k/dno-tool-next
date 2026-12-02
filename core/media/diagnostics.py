"""Диагностика медиадвижка PyAV / FFmpeg для окна «FFmpeg».

Проверка идёт в потоке ядра; события (у каждого client_id и run_id):
`media.report` {version, encoders, filters, formats}, `media.encoder` {codec, device, error},
`media.finished` {error}.
"""

from __future__ import annotations

import logging
import threading
from core.context import CtxThread
from typing import Any, Callable
from uuid import uuid4

log = logging.getLogger(__name__)


class MediaDiagnosticsService:
    def __init__(self, publish: Callable[[str, dict], Any]) -> None:
        self._publish = publish
        self._lock = threading.Lock()
        self._runs: dict[str, threading.Event] = {}

    def start(self, client_id: str, check_gpu: bool) -> str:
        run_id = uuid4().hex
        cancel = threading.Event()
        with self._lock:
            self._runs[run_id] = cancel
        CtxThread(target=self._run, args=(client_id, run_id, check_gpu, cancel), name="media-diagnostics",
                         daemon=True).start()
        return run_id

    def cancel(self, run_id: str) -> bool:
        with self._lock:
            cancel = self._runs.get(run_id)
        if cancel is None:
            return False
        cancel.set()
        return True

    def stop(self) -> None:
        with self._lock:
            for cancel in self._runs.values():
                cancel.set()

    def _run(self, client_id: str, run_id: str, check_gpu: bool, cancel: threading.Event) -> None:
        from core.media.encoders import VIDEO_ENCODERS, EncoderHardware, describe_probe_error, probe_encoder
        from core.media.service import get_media_service

        base = {"client_id": client_id, "run_id": run_id}
        error = ""
        try:
            if cancel.is_set():
                raise InterruptedError
            snapshot = get_media_service().capabilities()
            self._publish("media.report", {**base, "version": snapshot.version,
                                           "encoders": sorted(snapshot.encoders), "filters": sorted(snapshot.filters),
                                           "formats": sorted(snapshot.formats)})
            if check_gpu:
                hardware = EncoderHardware.detect(cancel)
                candidates = [(codec, "") for codec in ("libx264", "libx265") if codec in snapshot.encoders]
                candidates.extend((codec, device) for codec in VIDEO_ENCODERS
                                  if EncoderHardware.is_hardware(codec) and codec in snapshot.encoders
                                  for device in hardware.devices_for(codec, None))
                for codec, device in candidates:
                    if cancel.is_set():
                        raise InterruptedError
                    problem = ""
                    try:
                        probe_encoder(codec, cancel, device)
                    except InterruptedError:
                        raise
                    except Exception as exc:  # noqa: BLE001 - итог пробы показывается окну
                        problem = describe_probe_error(exc)
                        log.warning("Проба кодировщика %s (%s): %s", codec, device or "по умолчанию", problem)
                    self._publish("media.encoder", {**base, "codec": codec, "device": device or "По умолчанию",
                                                    "error": problem})
                if not any(EncoderHardware.is_hardware(codec) for codec, _ in candidates):
                    self._publish("media.encoder", {**base, "codec": "GPU", "device": "", "error": hardware.error
                                                    or "Нет доступных GPU-кодировщиков из поддерживаемого приложением списка."})
        except InterruptedError:
            error = "Проверка отменена."
        except Exception as exc:  # noqa: BLE001 - граница потока проверки
            error = get_media_service().error(exc, "diagnostics").message
        finally:
            with self._lock:
                self._runs.pop(run_id, None)
            self._publish("media.finished", {**base, "error": error})
