"""PyAV ядра: загрузка и проверка возможностей FFmpeg.

FFmpeg поставляется внутри пакета PyAV и живёт только в процессе ядра; у клиента
свой FFmpeg (Qt Multimedia), общего комплекта библиотек не требуется.
"""

from __future__ import annotations

import hashlib
import locale
from dataclasses import dataclass
from typing import Any

ABI = {
    "libavcodec": 63,
    "libavformat": 63,
    "libavutil": 61,
    "libavfilter": 12,
    "libavdevice": 63,
    "libswscale": 10,
    "libswresample": 7,
}
REQUIRED_ENCODERS = frozenset(("libx264", "libx265", "aac", "libmp3lame", "png", "mjpeg"))


@dataclass(frozen=True)
class MediaCapabilities:
    identity: str
    version: str
    encoders: frozenset[str]
    filters: frozenset[str]
    formats: frozenset[str]


def load_pyav() -> Any:
    import av

    return av


def numeric_locale_is_c() -> bool:
    return locale.localeconv()["decimal_point"] == "."


def inspect_runtime() -> MediaCapabilities:
    """Проверяется в рабочем потоке до первой медиаоперации."""
    if not numeric_locale_is_c():
        raise RuntimeError("Числовая локаль процесса не C: FFmpeg не разберёт дробные параметры.")
    av = load_pyav()
    if any(av.library_versions.get(name, (0,))[0] != major for name, major in ABI.items()):
        raise RuntimeError("ABI медиабиблиотек PyAV несовместим с движком.")
    encoders: set[str] = set()
    for name in av.codecs_available:
        try:
            if av.Codec(name, "w").is_encoder:
                encoders.add(name)
        except ValueError:
            continue
    missing = REQUIRED_ENCODERS - encoders
    if missing:
        raise RuntimeError("Комплект FFmpeg неполон: " + ", ".join(sorted(missing)) + ".")
    version = f"PyAV {av.__version__}; FFmpeg {av.ffmpeg_version_info}"
    return MediaCapabilities(
        hashlib.sha256(version.encode("utf-8")).hexdigest(),
        version,
        frozenset(encoders),
        frozenset(av.filter.filters_available),
        frozenset(av.formats_available),
    )
