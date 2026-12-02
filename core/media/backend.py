"""Локальные операции PyAV; контейнеры и кадры освобождает поток операции."""

from __future__ import annotations

import hashlib
import math
import struct
from fractions import Fraction
from typing import TYPE_CHECKING, Any, cast

if TYPE_CHECKING:
    from av import VideoFrame

from core.media.metadata import ProbeMetadata, RawProbeMetadata, StreamMetadata
from core.media.runtime import load_pyav

from core.media.normalize import normalize_metadata
from core.media.types import OperationContext


def rotation_of(stream: Any) -> int:
    """Считать display matrix через поддерживаемое свойство PyAV 19."""
    data = stream.codec_context.coded_side_data.get("display_matrix")
    if data and len(data) == 36:
        matrix = struct.unpack("=9i", data)
        return round(-math.degrees(math.atan2(matrix[1], matrix[0]))) % 360
    try:
        return round(float(stream.metadata.get("rotate", 0))) % 360
    except (TypeError, ValueError):
        return 0


def stream_metadata(stream: Any) -> StreamMetadata:
    ctx = stream.codec_context
    result: dict[str, Any] = {
        "index": stream.index,
        "codec_type": stream.type,
        "codec_name": ctx.name if ctx else "",
        "time_base": str(stream.time_base),
        "tags": dict(stream.metadata),
    }
    if ctx is None:
        return cast(StreamMetadata, result)
    extra = ctx.extradata or b""
    result.update(
        codec_tag_string=ctx.codec_tag,
        profile=ctx.profile,
        extradata_size=len(extra),
        extradata_hash="SHA256:" + hashlib.sha256(extra).hexdigest() if extra else "",
    )
    for key in ("start_time", "duration"):
        value = getattr(stream, key)
        if value is not None and stream.time_base:
            result[key] = str(float(value * stream.time_base))
    if stream.type == "video":
        result.update(
            width=ctx.width,
            height=ctx.height,
            pix_fmt=ctx.format.name if ctx.format else "",
            avg_frame_rate=str(stream.average_rate or Fraction(0)),
            r_frame_rate=str(stream.base_rate or Fraction(0)),
            sample_aspect_ratio=f"{Fraction(stream.sample_aspect_ratio or 1).numerator}:{Fraction(stream.sample_aspect_ratio or 1).denominator}",
            level=ctx.level,
            color_space={
                0: "gbr",
                1: "bt709",
                2: "unknown",
                4: "fcc",
                5: "bt470bg",
                6: "smpte170m",
                7: "smpte240m",
                8: "ycgco",
                9: "bt2020nc",
                10: "bt2020c",
                11: "smpte2085",
                14: "ictcp",
            }.get(ctx.colorspace, str(ctx.colorspace)),
            color_range={0: "unknown", 1: "tv", 2: "pc"}.get(
                ctx.color_range, str(ctx.color_range)
            ),
            color_primaries=ctx.color_primaries,
            color_transfer=ctx.color_trc,
            chroma_location=ctx.chroma_sample_location,
            field_order={
                0: "unknown",
                1: "progressive",
                2: "tt",
                3: "bb",
                4: "tb",
                5: "bt",
            }.get(ctx.field_order, str(ctx.field_order)),
            side_data_list=[{"rotation": rotation_of(stream)}],
        )
    elif stream.type == "audio":
        result.update(
            sample_rate=str(ctx.sample_rate),
            channels=ctx.channels,
            channel_layout=ctx.layout.name,
            sample_fmt=ctx.format.name if ctx.format else "",
            frame_size=ctx.frame_size,
        )
    return cast(StreamMetadata, result)

def file_fingerprint(source: str) -> tuple[str, int, int, int, int]:
    """Отпечаток файла: путь, устройство, индекс, размер, время изменения."""
    import os
    from pathlib import Path

    path = Path(source).resolve()
    stat = path.stat()
    return (os.path.normcase(str(path)), stat.st_dev, stat.st_ino, stat.st_size, stat.st_mtime_ns)


class PyAVBackend:
    """Единственная реализация локального движка, без поиска CLI."""

    def probe(self, path: str, context: OperationContext) -> ProbeMetadata:
        av = load_pyav()
        context.check()
        fingerprint = file_fingerprint(path)
        with av.open(
            path,
            timeout=(5.0, 1.0),
            options={"probesize": "33554432", "analyzeduration": "10000000"},
        ) as container:
            context.check()
            data: RawProbeMetadata = {
                "streams": [stream_metadata(s) for s in container.streams],
                "format": {"format_name": container.format.name},
            }
            if container.duration is not None:
                data["format"]["duration"] = str(container.duration / av.time_base)
            if container.start_time is not None:
                data["format"]["start_time"] = str(container.start_time / av.time_base)
            result = normalize_metadata(path, data)
            result["duration_known"] = container.duration is not None
        context.check()
        if file_fingerprint(path) != fingerprint:
            raise ValueError("Исходник изменился во время анализа.")
        result["_source_fingerprint"] = fingerprint
        return result
