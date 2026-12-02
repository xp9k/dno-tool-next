"""Кодировщики видео: обнаружение GPU, аппаратный контекст и реальное пробное кодирование."""

from __future__ import annotations

import json
import os
import re
import subprocess
import sys
import tempfile
import threading
import time
from dataclasses import dataclass
from fractions import Fraction
from pathlib import Path
from typing import Any

VIDEO_ENCODERS = (
    "libx264",
    "libx265",
    "h264_nvenc",
    "hevc_nvenc",
    "h264_qsv",
    "hevc_qsv",
    "h264_amf",
    "hevc_amf",
    "h264_vaapi",
    "hevc_vaapi",
)


def describe_probe_error(error: BaseException) -> str:
    """Сообщение пробы вместе с очищенным текстом FFmpeg, если он есть."""
    message = str(error)
    media = getattr(error, "error", None)
    detail = getattr(media, "detail", "")
    if detail and detail not in message:
        return f"{message} FFmpeg: {detail}"
    return message


def _check(cancel: threading.Event) -> None:
    if cancel.is_set():
        raise InterruptedError


@dataclass(frozen=True)
class GpuAdapter:
    vendor: str
    name: str
    device: str = ""


@dataclass(frozen=True)
class EncoderHardware:
    adapters: tuple[GpuAdapter, ...] = ()
    platform: str = sys.platform
    error: str = ""

    @staticmethod
    def is_hardware(codec: str) -> bool:
        return codec.endswith(("_nvenc", "_amf", "_qsv", "_vaapi", "_videotoolbox", "_v4l2m2m", "_omx", "_mediacodec",
                               "_d3d12va"))

    def devices_for(self, codec: str, device: str | None = None) -> tuple[str, ...]:
        """None перечисляет устройства; пустая строка сохраняет выбор по умолчанию."""
        if not self.is_hardware(codec):
            return ("",)
        if codec.endswith(("_vaapi", "_qsv")) and self.platform == "linux":
            paths = tuple(adapter.device for adapter in self.adapters
                          if adapter.device and (not codec.endswith("_qsv") or adapter.vendor == "intel"))
            if device is None:
                return paths
            return (device,) if (device or "/dev/dri/renderD128") in paths else ()
        vendors = {adapter.vendor for adapter in self.adapters}
        if codec.endswith("_nvenc") and "nvidia" in vendors:
            return ("",)
        if codec.endswith("_amf") and "amd" in vendors:
            return ("",)
        if codec.endswith("_qsv") and self.platform == "win32" and "intel" in vendors:
            return ("",)
        if codec.endswith("_d3d12va") and self.platform == "win32" and vendors:
            return ("",)
        return ()

    @classmethod
    def detect(cls, cancel: threading.Event) -> "EncoderHardware":
        """Ошибка обнаружения не подменяется перебором всех драйверов FFmpeg."""
        _check(cancel)
        try:
            if sys.platform == "win32":
                return cls(cls._windows(cancel), platform=sys.platform)
            if sys.platform == "linux":
                return cls(cls._linux(cancel), platform=sys.platform)
            return cls(platform=sys.platform, error="Обнаружение GPU на этой платформе не поддерживается.")
        except InterruptedError:
            raise
        except (OSError, ValueError, TypeError, TimeoutError) as error:
            return cls(platform=sys.platform, error=f"Не удалось определить доступные GPU: {error}")

    @staticmethod
    def _vendor(value: str) -> str:
        match = re.search(r"(?:VEN_|0x)([0-9a-f]{4})", value, re.IGNORECASE)
        return {"1002": "amd", "10de": "nvidia", "8086": "intel"}.get(match[1].lower() if match else "", "")

    @classmethod
    def _windows(cls, cancel: threading.Event) -> tuple[GpuAdapter, ...]:
        """CIM включает и вторую видеокарту без подключённого монитора."""
        command = (
            "[Console]::OutputEncoding = [System.Text.Encoding]::UTF8; "
            "@(Get-CimInstance Win32_VideoController -ErrorAction Stop | "
            "Where-Object { $_.ConfigManagerErrorCode -eq 0 -and $_.Status -eq 'OK' } | "
            "Select-Object Name,PNPDeviceID) | ConvertTo-Json -Compress"
        )
        with tempfile.TemporaryFile() as output:
            process = subprocess.Popen(["powershell.exe", "-NoProfile", "-NonInteractive", "-Command", command],
                                       stdout=output, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL,
                                       creationflags=subprocess.CREATE_NO_WINDOW)
            try:
                deadline = time.monotonic() + 8
                while True:
                    _check(cancel)
                    if time.monotonic() >= deadline:
                        raise TimeoutError("Истекло время получения списка видеокарт.")
                    try:
                        code = process.wait(timeout=0.1)
                        break
                    except subprocess.TimeoutExpired:
                        pass
                if code != 0:
                    raise ValueError("Windows не предоставила список видеокарт.")
                output.seek(0)
                data = output.read(65537)
                if len(data) > 65536:
                    raise ValueError("Слишком большой список видеокарт.")
                return cls._windows_adapters(data.decode("utf-8-sig"))
            finally:
                if process.poll() is None:
                    process.kill()
                    process.wait()

    @classmethod
    def _windows_adapters(cls, text: str) -> tuple[GpuAdapter, ...]:
        records = json.loads(text) if text.strip() else []
        if isinstance(records, dict):
            records = [records]
        if not isinstance(records, list):
            raise TypeError("Некорректный список видеокарт Windows.")
        adapters = []
        for record in records:
            if not isinstance(record, dict):
                continue
            vendor = cls._vendor(str(record.get("PNPDeviceID", "")))
            if vendor:
                adapters.append(GpuAdapter(vendor, str(record.get("Name", vendor))))
        return tuple(adapters)

    @classmethod
    def _linux(cls, cancel: threading.Event, root: Path = Path("/sys/class/drm"),
               device_root: Path = Path("/dev/dri")) -> tuple[GpuAdapter, ...]:
        adapters = []
        for path in sorted(root.glob("renderD*")):
            _check(cancel)
            device = device_root / path.name
            if not device.exists() or not os.access(device, os.R_OK | os.W_OK):
                continue
            try:
                vendor = cls._vendor((path / "device/vendor").read_text().strip())
            except OSError:
                vendor = ""
            adapters.append(GpuAdapter(vendor, f"{vendor or 'GPU'} ({path.name})", str(device)))
        return tuple(adapters)


def encoder_acceleration(codec: str | None, device: str) -> Any:
    """PyAV сам загружает кадры в контекст выбранного кодировщика."""
    from av.codec.hwaccel import HWAccel

    if codec and codec.endswith(("_vaapi", "_qsv", "_d3d12va")):
        kind = codec.rsplit("_", 1)[1]
        selected = device or None
        if os.name != "nt" and kind in ("vaapi", "qsv"):
            selected = device or "/dev/dri/renderD128"
            if not re.fullmatch(r"/dev/dri/renderD[0-9]+", selected) or not os.access(selected, os.R_OK | os.W_OK):
                raise ValueError("Выбранное DRM-устройство отсутствует или недоступно.")
        elif device:
            raise ValueError("Явный путь DRM-устройства поддерживается только в Linux.")
        return HWAccel(kind, device=selected, allow_software_fallback=False)
    if device:
        raise ValueError("Явное DRM-устройство не применяется к выбранному кодировщику.")
    return None


def probe_encoder(codec: str, cancel: threading.Event, device: str = "") -> None:
    """Реальное пробное кодирование 0,24 с кадра 640×360 и проверка результата декодированием.

    Минимальные размеры ряда аппаратных кодировщиков больше 128×96, поэтому кадр 640×360.
    """
    from core.media.runtime import load_pyav
    from core.media.service import get_media_service
    from core.media.types import OperationContext

    service = get_media_service()
    if codec not in service.capabilities().encoders:
        raise ValueError("В комплекте FFmpeg отсутствует выбранный кодировщик.")
    av = load_pyav()
    context = OperationContext.with_timeout(12, cancel)
    with tempfile.TemporaryDirectory(prefix="dno-encoder-") as directory:
        output_path = str(Path(directory) / "probe.mkv")
        try:
            acceleration = encoder_acceleration(codec, device)
            with av.open(output_path, "w", format="matroska") as output:
                fps = Fraction(25)
                stream = output.add_stream(codec, rate=fps, hwaccel=acceleration)
                stream.width, stream.height = 640, 360
                stream.time_base = 1 / fps
                stream.codec_context.time_base = 1 / fps
                stream.pix_fmt = "yuv420p"
                if acceleration is not None:
                    stream.codec_context.sw_format = "nv12"
                    stream.pix_fmt = "nv12"
                stream.codec_context.open()
                for index in range(6):
                    context.check()
                    frame = av.VideoFrame(640, 360, "yuv420p")
                    for plane in frame.planes:
                        plane.update(bytes([16 + index * 30]) * plane.buffer_size)
                    if acceleration is not None:
                        frame = frame.reformat(format="nv12")
                    frame.pts = index
                    for packet in stream.encode(frame):
                        output.mux(packet)
                for packet in stream.encode(None):
                    output.mux(packet)
            service.verify(output_path, context)
        except InterruptedError:
            raise
        except Exception as error:  # noqa: BLE001 - причина отказа показывается пользователю
            if EncoderHardware.is_hardware(codec):
                raise ValueError("Реальное пробное кодирование на выбранном GPU не удалось. Проверьте устройство и драйвер. "
                                 + describe_probe_error(error)) from None
            raise
