"""Настройки камер ЕЦХД: модель и проверка.

Параметры записи и опроса - раздел настроек `camera` (плеер и встроенный просмотр нужны только приложению и хранятся у пользователя); сами камеры и их ссылки на
учётные данные - таблица `cameras` (core/cameras/tables.py). Строгая проверка при
сохранении, при чтении восстанавливаются исправные поля.
"""

from __future__ import annotations

import logging
import math
import re
from copy import deepcopy
from dataclasses import dataclass, field
from uuid import uuid4

logger = logging.getLogger(__name__)


@dataclass
class CameraConfig:
    """Настройки интеграции камер видеонаблюдения ЕЦХД.

    Структура ``cameras`` - иерархия ``{address: {cabinet: {camera_name: ip}}}``.
    Адрес - IP/имя с необязательными портом и путём, например ``10.161.27.201:554/onvif1``.

    Учётные данные RTSP - записи учётных данных камер (core/storage/credentials.py, область
    cameras): свои учётные данные камеры ``camera_credentials[iid камеры]``, иначе
    учётные данные по умолчанию, иначе без авторизации.
    """

    camera_credentials: dict = field(default_factory=dict)  # {iid камеры: iid учётных данных}
    timeout: int = 2  # Таймаут TCP-пинга RTSP-порта (секунды)
    ping_interval: int = (
        20  # Интервал опроса камер (секунды) - default DEFAULT_PING_INTERVAL
    )
    output: str = ""  # Каталог записи (пусто = домашняя папка); те же %токены%
    path_mask: str = ""  # Шаблон пути: %addr%/%cabinet%/%camera%/%year%/%month%/%day%/%hour%/%min%/%sec%
    file_mask: str = ""  # Шаблон имени: те же %токены% + strftime (%Y_%m_%d__%H_%M_%S)
    max_record_hours: float = 0.0  # Авт-останов записи через N часов (0 = без лимита)
    min_free_gb: float = 1.0  # Минимум свободного места на диске для старта (ГБ)
    cameras: dict = field(default_factory=dict)
    camera_ids: dict = field(default_factory=dict)
    max_simultaneous: int = 32
    ping_workers: int = 8
    network_timeout: int = 10
    stale_timeout: int = 30
    reconnect_grace: int = 120  # Сколько секунд переподключаться внутри текущего файла
    record_video: str = "copy"  # copy (из потока) | h264 | h265
    record_encoder: str = "cpu"  # cpu | gpu (аппаратный, с откатом на cpu)
    record_crf: int = 23  # Качество при перекодировании (меньше = лучше)
    record_audio: str = "auto"  # auto (из потока) | aac | opus | flac | pcm | none
    record_preset: str = "fast"  # fast | balanced | quality - скорость кодера
    record_resolution: str = "source"  # source | потолок размера кадра WxH
    record_gop: int = 2  # Интервал ключевых кадров, секунды
    record_max_fps: int = 0  # Потолок частоты кадров (0 = как в потоке)
    record_video_bitrate: int = 0  # Целевой битрейт видео, кбит/с (0 = по CRF)
    record_audio_bitrate: int = 128  # Битрейт AAC/Opus, кбит/с
    record_audio_rate: int = 0  # Частота дискретизации, Гц (0 = как в потоке)
    record_audio_channels: int = 0  # 0 = как в потоке, 1 = моно, 2 = стерео
    offline_failures: int = 3
    retry_max: int = 60
    segment_minutes: int = 60
    segment_mb: int = 1024
    emergency_free_gb: float = 0.5


# Поля дерева камер: хранятся в таблице cameras, а не в разделе настроек.
TREE_FIELDS = ("cameras", "camera_ids", "camera_credentials")


def normalize_camera_config(data: dict, *, strict: bool = True) -> CameraConfig:
    """Проверить настройки камер; при чтении восстановить исправные поля."""
    defaults = CameraConfig()
    result = deepcopy(defaults)
    if not isinstance(data, dict):
        if strict:
            raise ValueError("Настройки камер должны быть объектом")
        return result

    def invalid(message: str) -> None:
        if strict:
            raise ValueError(message)
        logger.warning("Настройки камер: %s", message)

    unknown = set(data) - set(defaults.__dataclass_fields__)
    if unknown:
        invalid("Неизвестные поля настроек камер")
    for key in ("output", "path_mask", "file_mask"):
        value = data.get(key, getattr(defaults, key))
        if not isinstance(value, str):
            invalid(f"Поле {key} должно быть строкой")
        else:
            setattr(result, key, value)
    for key, choices in (
        ("record_video", ("copy", "h264", "h265")),
        ("record_encoder", ("cpu", "gpu")),
        ("record_audio", ("auto", "aac", "opus", "flac", "pcm", "none")),
        ("record_preset", ("fast", "balanced", "quality")),
        (
            "record_resolution",
            ("source", "3840x2160", "2560x1440", "1920x1080", "1280x720", "854x480", "640x360"),
        ),
        ("record_audio_rate", (0, 16000, 24000, 32000, 44100, 48000)),
        ("record_audio_channels", (0, 1, 2)),
    ):
        value = data.get(key, getattr(defaults, key))
        expected_type = (
            int
            if key in ("record_audio_rate", "record_audio_channels")
            else str
        )
        if type(value) is not expected_type or value not in choices:
            invalid(f"Поле {key}: допустимы {', '.join(map(str, choices))}")
        else:
            setattr(result, key, value)
    ranges = {
        "timeout": (1, 10),
        "ping_interval": (5, 300),
        "max_simultaneous": (1, 256),
        "ping_workers": (1, 32),
        "network_timeout": (1, 120),
        "stale_timeout": (5, 600),
        "reconnect_grace": (0, 3600),
        "record_crf": (15, 40),
        "record_gop": (1, 10),
        "record_max_fps": (0, 60),
        "record_video_bitrate": (0, 20000),
        "record_audio_bitrate": (32, 320),
        "offline_failures": (1, 10),
        "retry_max": (3, 600),
        "segment_minutes": (0, 1440),
        "segment_mb": (0, 1048576),
    }
    for key, (low, high) in ranges.items():
        value = data.get(key, getattr(defaults, key))
        if type(value) is not int or not low <= value <= high:
            invalid(f"Поле {key}: требуется целое число {low}..{high}")
            if not strict and type(value) is int:
                setattr(result, key, value)
        else:
            setattr(result, key, value)
    for key, high in (
        ("max_record_hours", 720),
        ("min_free_gb", 100000),
        ("emergency_free_gb", 100000),
    ):
        value = data.get(key, getattr(defaults, key))
        if (
            type(value) not in (int, float)
            or not math.isfinite(value)
            or not 0 <= value <= high
        ):
            invalid(f"Поле {key}: требуется число 0..{high}")
            if not strict and type(value) in (int, float) and math.isfinite(value):
                setattr(result, key, value)
        else:
            setattr(result, key, float(value))
    source = data.get("cameras", {})
    ids = data.get("camera_ids", {})
    if not isinstance(ids, dict):
        raise ValueError("Некорректный реестр идентификаторов камер")
    used = set()
    if not isinstance(source, dict):
        raise ValueError("Список камер должен быть объектом")
    for addr, cabs in source.items():
        if (
            not isinstance(addr, str)
            or not isinstance(cabs, dict)
        ):
            raise ValueError("Некорректный адрес в дереве камер")
        result.cameras[addr] = {}
        for cab, cams in cabs.items():
            if (
                not isinstance(cab, str)
                or not isinstance(cams, dict)
            ):
                raise ValueError("Некорректный кабинет в дереве камер")
            result.cameras[addr][cab] = {}
            for name, host in cams.items():
                if (
                    not isinstance(name, str)
                    or not isinstance(host, str)
                ):
                    raise ValueError("Некорректная камера в дереве")
                key = f"{addr}::{cab}::{name}"
                iid = ids.get(key)
                if (
                    not isinstance(iid, str)
                    or re.fullmatch(r"[0-9a-f]{32}", iid) is None
                ):
                    iid = uuid4().hex
                if iid in used:
                    invalid("Идентификатор камеры повторяется")
                    iid = uuid4().hex
                used.add(iid)
                result.camera_ids[key] = iid
                result.cameras.setdefault(addr, {}).setdefault(cab, {})[name] = host
                if strict:
                    from core.cameras.model import CameraModel

                    model = CameraModel(
                        addr,
                        cab,
                        name,
                        host,
                        output_path=result.output,
                        path_mask=result.path_mask,
                        file_mask=result.file_mask,
                        iid=iid,
                    )
                    model.record_file()
    # Существование учётных данных проверяет хранилище (core/cameras/store.py): нужна база.
    links = data.get("camera_credentials", {})
    if not isinstance(links, dict):
        invalid("Учётные данные камер по идентификаторам должны быть объектом")
        links = {}
    known = set(result.camera_ids.values())
    for camera_iid, credential_iid in links.items():
        if not isinstance(camera_iid, str) or not isinstance(credential_iid, str):
            invalid("Некорректная ссылка камеры на учётные данные")
        elif camera_iid in known and credential_iid:
            result.camera_credentials[camera_iid] = credential_iid
    if strict:
        from core.cameras.model import CameraModel

        sample = CameraModel(
            "Адрес",
            "Кабинет",
            "Камера",
            "192.0.2.1",
            output_path=result.output,
            path_mask=result.path_mask,
            file_mask=result.file_mask,
        )
        sample.record_file()
    return result
