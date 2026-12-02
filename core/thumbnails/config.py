"""Настройки миниатюр экранов: раздел `thumbnails` settings.json (общий с dno-tool).

Чтение терпит повреждения: неверное значение заменяется значением по умолчанию, старые
ключи `veyon.thumbnail_*` и `web.thumbnail_stagger_sec` переносятся, конфликтующие
лимиты согласуются с управляющим лимитом. Файл при чтении не пишется. Запись - частичное
изменение с проверкой связей на полном снимке (`merge_thumbnail_settings`).
"""

from __future__ import annotations

import logging
import math
from dataclasses import asdict, dataclass, field
from typing import Any

log = logging.getLogger(__name__)

THREAD_POOL_RANGE = (1, 64)
# Абсолютный предел стороны миниатюры при любой настройке.
ABSOLUTE_MAX_THUMBNAIL_DIMENSION = 4096
BACKENDS = ("veyon", "vnc")


@dataclass
class ThumbnailResourceConfig:
    """Общий кэш кадров и число записей сеансов."""

    cache_bytes: int = 33_554_432
    cache_entries: int = 512
    max_session_records: int = 256
    max_thumbnail_dimension: int = 2048


@dataclass
class ThumbnailConnectionConfig:
    """Лимиты подключений одного источника, который держит полный экран хоста: VNC (группа `vnc`)
    и Veyon напрямую к Veyon Server (группа `veyon`). У каждого источника свои значения."""

    max_sessions: int = 32
    memory_budget_bytes: int = 512 * 1024**2
    capture_timeout_sec: float = 10.0
    poll_timeout_sec: float = 0.2
    auth_backoff_sec: float = 30.0
    max_image_variants: int = 4
    max_screen_pixels: int = 33_177_600


THUMBNAIL_RESOURCE_RANGES = {
    "cache_bytes": (1, 1024**3),
    "cache_entries": (1, 16384),
    "max_session_records": (1, 4096),
    "max_thumbnail_dimension": (1, 4096),
}
# Совместимое имя: лимиты VNC - та же структура.
ThumbnailVncConfig = ThumbnailConnectionConfig
# Группы лимитов подключений по источникам и все группы раздела.
CONNECTION_GROUPS = ("vnc", "veyon")
GROUPS = ("resources", *CONNECTION_GROUPS)

THUMBNAIL_VNC_RANGES = {
    "max_sessions": (1, 256),
    "memory_budget_bytes": (1, 4 * 1024**3),
    "capture_timeout_sec": (0.1, 120.0),
    "poll_timeout_sec": (0.01, 120.0),
    "auth_backoff_sec": (0.1, 300.0),
    "max_image_variants": (1, 32),
    "max_screen_pixels": (1, 64_000_000),
}


@dataclass
class ThumbnailConfig:
    """Параметры кадра и расписания, общие для всех источников."""

    backend: str = "veyon"
    interval_sec: int = 5
    stagger_sec: float = 3.0  # разброс первого захвата
    quality: int = 75
    compression: int = 3
    width: int = 128
    format: str = "png"
    scale: int = 2
    style: str = "monitor"
    require_online: bool = True
    thread_count: int = 8  # потоки захвата; новый лимит применяется сразу
    resources: ThumbnailResourceConfig = field(default_factory=ThumbnailResourceConfig)
    vnc: ThumbnailConnectionConfig = field(default_factory=ThumbnailConnectionConfig)
    veyon: ThumbnailConnectionConfig = field(default_factory=ThumbnailConnectionConfig)

    def connection(self, backend: str) -> ThumbnailConnectionConfig:
        """Лимиты подключений источника (`vnc` или `veyon`)."""
        return self.veyon if backend == "veyon" else self.vnc


_INT_RANGES = {
    "thread_count": THREAD_POOL_RANGE,
    "interval_sec": (1, 60),
    "quality": (0, 100),
    "compression": (0, 9),
    "width": (1, 4096),
    "scale": (1, 4),
}


def validate_thumbnail_backend(value: object, allow_none: bool = False) -> str | None:
    """Источник без приведения типов; None - наследовать (для хоста)."""
    if value is None and allow_none:
        return None
    if isinstance(value, str) and value in BACKENDS:
        return value
    raise ValueError("thumbnail_backend must be 'veyon' or 'vnc'")


def validate_thumbnail_settings(data: dict) -> dict:
    """Проверить частичные настройки: неизвестные ключи и приведение типов отклоняются."""
    if not isinstance(data, dict):
        raise ValueError("Thumbnail settings must be a dictionary")  # noqa: TRY004
    known = ThumbnailConfig.__dataclass_fields__
    for key, value in data.items():
        if key not in known:
            raise ValueError("Unknown thumbnail setting")
        if key == "backend":
            validate_thumbnail_backend(value)
        elif key in GROUPS:
            _validate_group(key, value)
        elif key in _INT_RANGES:
            minimum, maximum = _INT_RANGES[key]
            if type(value) is not int or not minimum <= value <= maximum:
                raise ValueError(f"Thumbnail {key} must be an integer in {minimum}..{maximum}")
        elif key == "require_online":
            if type(value) is not bool:
                raise ValueError("Thumbnail require_online must be a boolean")
        elif key == "stagger_sec":
            if type(value) not in (int, float) or not 0 <= value <= 30:
                raise ValueError("Thumbnail stagger_sec must be a number in 0..30")
        elif key == "format":
            if not isinstance(value, str) or value not in ("png", "jpeg"):
                raise ValueError("Thumbnail format must be 'png' or 'jpeg'")
        elif key == "style" and (not isinstance(value, str) or value not in ("monitor", "plain")):
            raise ValueError("Thumbnail style must be 'monitor' or 'plain'")
    return {key: dict(value) if isinstance(value, dict) else value for key, value in data.items()}


def _validate_group(name: str, data: object) -> None:
    if not isinstance(data, dict):
        raise ValueError(f"Thumbnail {name} must be a dictionary")
    ranges = THUMBNAIL_RESOURCE_RANGES if name == "resources" else THUMBNAIL_VNC_RANGES
    for key, value in data.items():
        if key not in ranges:
            raise ValueError(f"Unknown thumbnail {name} setting")
        minimum, maximum = ranges[key]
        numeric = type(value) in (int, float) if key.endswith("_sec") else type(value) is int
        if not numeric or not math.isfinite(value) or not minimum <= value <= maximum:
            raise ValueError(f"Thumbnail {name}.{key} must be in {minimum}..{maximum}")


def merge_thumbnail_settings(current: ThumbnailConfig, data: dict) -> ThumbnailConfig:
    """Наложить частичное изменение и проверить связи на полном снимке."""
    partial = validate_thumbnail_settings(data)
    values = asdict(current)
    for key, value in partial.items():
        if key in GROUPS:
            values[key].update(value)
        else:
            values[key] = value
    validate_thumbnail_settings(values)
    if values["width"] > values["resources"]["max_thumbnail_dimension"]:
        raise ValueError("Thumbnail width exceeds max_thumbnail_dimension")
    for group in CONNECTION_GROUPS:
        name = group.upper() if group == "vnc" else group.capitalize()
        if values[group]["max_sessions"] > values["resources"]["max_session_records"]:
            raise ValueError(f"{name} max_sessions exceeds max_session_records")
        if values[group]["poll_timeout_sec"] > values[group]["capture_timeout_sec"]:
            raise ValueError(f"{name} poll_timeout_sec exceeds capture_timeout_sec")
    values["resources"] = ThumbnailResourceConfig(**values["resources"])
    for group in CONNECTION_GROUPS:
        values[group] = ThumbnailConnectionConfig(**values[group])
    return ThumbnailConfig(**values)


def _thread_count(data: dict[str, Any]) -> int:
    """Потоки захвата: явный thumbnails.thread_count, иначе наибольший старый лимит."""
    def section(name: str) -> dict[str, Any]:
        value = data.get(name, {})
        return value if isinstance(value, dict) else {}

    def valid(value: Any) -> int | None:
        if type(value) is int and THREAD_POOL_RANGE[0] <= value <= THREAD_POOL_RANGE[1]:
            return value
        return None

    thumbnails, network, web = section("thumbnails"), section("network"), section("web")
    if "thread_count" in thumbnails:
        value = valid(thumbnails["thread_count"])
        if value is None:
            log.warning("Invalid thumbnails.thread_count; using default")
            return 8
        return value
    legacy = [
        valid(sect[key])
        for sect, key in ((network, "thread_count"), (network, "status_thread_count"),
                          (web, "thread_count"), (web, "thumb_thread_count"), (web, "status_thread_count"))
        if key in sect
    ]
    return max([value for value in legacy if value is not None], default=8)


def load_thumbnail_config(data: Any) -> ThumbnailConfig:
    """Собрать настройки из документа settings.json; файл не меняется."""
    if not isinstance(data, dict):
        return ThumbnailConfig()
    new = data.get("thumbnails", {})
    if not isinstance(new, dict):
        log.warning("Invalid thumbnails section; migrating legacy settings")
        new = {}
    legacy = data.get("veyon", {}) if isinstance(data.get("veyon"), dict) else {}
    web = data.get("web", {}) if isinstance(data.get("web"), dict) else {}
    values = asdict(ThumbnailConfig())
    values["thread_count"] = _thread_count(data)
    for key in values:
        if key == "thread_count":
            continue
        if key in GROUPS:
            group = new.get(key, {})
            if not isinstance(group, dict):
                log.warning("Invalid thumbnail %s section; using defaults", key)
                continue
            for name, value in group.items():
                try:
                    _validate_group(key, {name: value})
                    values[key][name] = value
                except ValueError:
                    log.warning("Invalid thumbnail %s.%s; using default", key, name)
            continue
        if key in new:
            value = new[key]
        elif key == "stagger_sec" and "thumbnail_stagger_sec" in web:
            value = web["thumbnail_stagger_sec"]
        elif key != "backend" and f"thumbnail_{key}" in legacy:
            value = legacy[f"thumbnail_{key}"]
        else:
            continue
        try:
            values[key] = validate_thumbnail_settings({key: value})[key]
        except ValueError:
            log.warning("Invalid thumbnail %s; using default", key)
    # При чтении управляющие лимиты главнее: зависимые значения ограничиваются ими.
    for group, dependent, limit in (
        (values, "width", values["resources"]["max_thumbnail_dimension"]),
        *((values[name], "max_sessions", values["resources"]["max_session_records"]) for name in CONNECTION_GROUPS),
        *((values[name], "poll_timeout_sec", values[name]["capture_timeout_sec"]) for name in CONNECTION_GROUPS),
    ):
        if group[dependent] > limit:
            log.warning("Conflicting thumbnail %s; clamping to limit", dependent)
            group[dependent] = limit
    return merge_thumbnail_settings(ThumbnailConfig(), values)


def thumbnail_dimensions(config: ThumbnailConfig, icon_width: int) -> tuple[int, int]:
    """Размер запроса кадра для плитки шириной icon_width: ширина × scale, высота 16:9."""
    maximum = min(config.resources.max_thumbnail_dimension, ABSOLUTE_MAX_THUMBNAIL_DIMENSION)
    width = max(1, min(maximum, icon_width * config.scale))
    return width, max(1, width * 9 // 16)
