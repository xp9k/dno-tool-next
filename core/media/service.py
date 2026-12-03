"""Фасад медиадвижка ядра (PyAV): анализ, проверка файла, кадры и запись камеры.

Безопасные для показа ошибки - `MediaError`; нативный текст FFmpeg очищается
`sanitize_detail` (без адресов, путей и паролей).
"""

from __future__ import annotations

import errno
import importlib
import importlib.machinery
import logging
import threading
from pathlib import Path
from collections.abc import Callable, Generator
from typing import Any, BinaryIO, TypeVar

from core.media.backend import PyAVBackend
from core.media.failures import sanitize_detail
from core.media.metadata import MetadataCache, ProbeMetadata
from core.media.runtime import MediaCapabilities, inspect_runtime, load_pyav
from core.media.types import (
    MediaError,
    MediaOperationError,
    MediaResult,
    OperationContext,
    OperationStatus,
    RecordOptions,
)

T = TypeVar("T")
log = logging.getLogger(__name__)
_service_lock = threading.Lock()
_service: "MediaService | None" = None


def import_pyav_modules() -> list[str]:
    """Импортировать все модули пакета `av` (расширения и .py), вернуть их имена.

    PyAV подгружает часть расширений лениво (например, `av.subtitles.stream` при открытии
    потока). В сборке они лежат в каталоге распаковки, закрытом для пользователя сеанса, и
    первый ленивый импорт из потока `as_user` заканчивался «No module named». Поэтому всё,
    что есть на диске, загружается заранее, с правами ядра.
    """
    import av

    suffixes = sorted([*importlib.machinery.EXTENSION_SUFFIXES, ".py"], key=len, reverse=True)
    loaded: list[str] = []
    for root in map(Path, av.__path__):
        for path in sorted(root.rglob("*")):
            if not path.is_file() or "__pycache__" in path.parts:
                continue
            suffix = next((item for item in suffixes if path.name.endswith(item)), None)
            if suffix is None:
                continue
            parts = list(path.relative_to(root).parent.parts)
            stem = path.name[: -len(suffix)]
            if stem == "__main__":
                continue
            if stem != "__init__":
                parts.append(stem)
            name = ".".join(["av", *parts])
            try:
                importlib.import_module(name)
            except Exception as error:  # noqa: BLE001 - необязательный модуль не должен ронять запись
                log.debug("Модуль %s не загружен: %s", name, error)
                continue
            loaded.append(name)
    return loaded


class MediaService:
    """Хранит только неизменяемые возможности; медиаконтексты - в задании."""

    def __init__(self) -> None:
        self._backend = PyAVBackend()
        self._runtime: MediaCapabilities | None = None
        self._runtime_lock = threading.Lock()

    def capabilities(self) -> MediaCapabilities:
        with self._runtime_lock:
            if self._runtime is None:
                try:
                    self._runtime = inspect_runtime()
                except (ImportError, OSError, RuntimeError) as error:
                    # Сообщение для показа общее; причина нужна журналу ядра.
                    log.error("Медиабиблиотеки PyAV/FFmpeg не загрузились: %s: %s", type(error).__name__, error)
                    raise MediaOperationError(MediaError(
                        "runtime", "init",
                        "Не удалось загрузить медиабиблиотеки PyAV/FFmpeg. Проверьте поставку приложения.",
                        getattr(error, "errno", None), str(error))) from None
            return self._runtime

    def preload(self) -> None:
        """Загрузить PyAV и модули движка целиком, пока поток работает с правами ядра.

        Расширения PyAV и FFmpeg лежат в каталоге распаковки сборки (в нём доступ
        только владельцу ядра): поток, работающий от имени пользователя сеанса
        (`as_user`), их первый раз уже не откроет.
        """
        self.capabilities()
        import_pyav_modules()
        import core.media.camera  # noqa: F401
        import core.media.encoders  # noqa: F401

    @property
    def identity(self) -> str:
        return self.capabilities().identity

    def execute(self, operation: Callable[[], T], context: OperationContext, stage: str) -> MediaResult[T]:
        """Единственная терминальная запись результата верхнеуровневой операции."""
        try:
            context.check()
            value = operation()
            context.check()
            result = MediaResult(OperationStatus.SUCCESS, value)
        except InterruptedError:
            result = MediaResult(OperationStatus.CANCELLED)
        except Exception as error:  # noqa: BLE001 - граница нативной операции
            result = MediaResult(OperationStatus.ERROR, error=self.error(error, stage))
        return context.finish(result)

    @staticmethod
    def error(error: Exception, stage: str) -> MediaError:
        if isinstance(error, MediaOperationError):
            return error.error
        if isinstance(error, TimeoutError):
            return MediaError("timeout", stage, "Превышено время ожидания медиаданных.")
        code = getattr(error, "errno", None)
        if code in (errno.ETIMEDOUT, 1414092869):
            return MediaError("timeout", stage, "Превышено время ожидания медиаданных.", code)
        if code == errno.ENOSPC:
            return MediaError("disk", stage, "Недостаточно места для записи медиафайла.", code)
        # Исключения PyAV могут содержать URL, пароли и нативную диагностику.
        if type(error).__module__.startswith("av."):
            category = "auth" if code in (401, 403, 825242872, 858797304) else "media"
            return MediaError(
                category, stage,
                "Отказ авторизации камеры." if category == "auth"
                else "FFmpeg не смог прочитать или записать медиаданные.",
                code, sanitize_detail(error))
        return MediaError("operation", stage, str(error))

    def probe(self, path: str, context: OperationContext) -> ProbeMetadata:
        context.check()
        key = MetadataCache.key(path, self.identity)
        cached = MetadataCache.get(key)
        if cached is not None:
            return cached
        try:
            result = self._backend.probe(path, context)
        except InterruptedError:
            raise
        except Exception as error:  # noqa: BLE001 - граница нативной операции
            raise MediaOperationError(self.error(error, "probe")) from None
        MetadataCache.put(key, result)
        return result

    def verify(self, path: str, context: OperationContext) -> None:
        """Проверить весь медиарезультат декодированием с ограниченной памятью."""
        self.capabilities()
        av = load_pyav()
        with av.open(path, timeout=(5.0, 1.0)) as container:
            streams = [s for s in container.streams if s.type in ("video", "audio")]
            counts = dict.fromkeys((s.index for s in streams), 0)
            for stream in streams:
                stream.codec_context.thread_count = 1
            for packet in container.demux(streams):
                context.check()
                for _frame in packet.decode():
                    context.check()
                    counts[packet.stream.index] += 1
            if not counts or any(count == 0 for count in counts.values()):
                raise ValueError("Результат содержит пустой или нечитаемый медиапоток.")

    def camera_frames(self, url: str, size: tuple[int, int] | None, context: OperationContext,
                      timeout: float = 10) -> Generator[Any, None, None]:
        from core.media.camera import camera_frames

        self.capabilities()
        try:
            yield from camera_frames(url, size, context, timeout)
        except InterruptedError:
            raise
        except Exception as error:  # noqa: BLE001 - граница нативной операции
            raise MediaOperationError(self.error(error, "camera")) from None

    def record_camera(self, url: str, output: BinaryIO, context: OperationContext, timeout: float = 10,
                      options: RecordOptions | None = None) -> None:
        from core.media.camera import record_camera

        self.capabilities()
        try:
            record_camera(url, output, context, timeout, options)
        except InterruptedError:
            raise
        except Exception as error:  # noqa: BLE001 - граница нативной операции
            raise MediaOperationError(self.error(error, "record")) from None

    def record_stream(self, url: str, output: BinaryIO, context: OperationContext, timeout: float = 10,
                      options: RecordOptions | None = None) -> None:
        from core.media.camera import record_stream

        self.capabilities()
        try:
            record_stream(url, output, context, timeout, options)
        except InterruptedError:
            raise
        except Exception as error:  # noqa: BLE001 - граница нативной операции
            raise MediaOperationError(self.error(error, "record")) from None


def get_media_service() -> MediaService:
    global _service
    with _service_lock:
        if _service is None:
            _service = MediaService()
        return _service
