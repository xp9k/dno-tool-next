"""Иконки тем для веб-интерфейса: те же zip-архивы, что у клиента (`assets/icons/<тема>.zip`).

Каталог ассетов: `DNO_ASSETS`, рядом с исполняемым файлом ядра в сборке
(`assets/`), иначе `client/assets` проекта. Файл ищется в теме из settings.json
(`icon_theme`), затем в теме по умолчанию `flat`, как у клиента.
"""

from __future__ import annotations

import base64
import json
import math
import mimetypes
import os
import sys
import threading
import zipfile
from pathlib import Path
from typing import Any
from xml.etree import ElementTree

FALLBACK_THEME = "flat"
DEFAULT_LAYOUT = {
    "viewBox": [12.0, 12.0, 104.0, 106.0],
    "hole": [18.0, 26.125, 92.0, 51.75],
    "overlay": "thumb_template.svg",
    "underlay": None,
}

_lock = threading.Lock()
_zip_cache: dict[Path, tuple[float, dict[str, bytes]]] = {}


def assets_dir() -> Path:
    override = os.environ.get("DNO_ASSETS")
    if override:
        return Path(override)
    if getattr(sys, "frozen", False):
        return Path(sys.executable).resolve().parent / "assets"
    return Path(__file__).resolve().parents[2] / "client" / "assets"


def _theme_files(theme: str) -> dict[str, bytes]:
    """Содержимое zip темы: имя файла (без каталогов) -> байты; перечитывается при изменении."""
    if not theme or any(c in theme for c in "/\\.:"):
        return {}
    path = assets_dir() / "icons" / f"{theme}.zip"
    try:
        stamp = path.stat().st_mtime
    except OSError:
        return {}
    with _lock:
        cached = _zip_cache.get(path)
        if cached is not None and cached[0] == stamp:
            return cached[1]
    files: dict[str, bytes] = {}
    try:
        with zipfile.ZipFile(path) as archive:
            for info in archive.infolist():
                if not info.is_dir():
                    files[info.filename.rsplit("/", 1)[-1]] = archive.read(info)
    except (OSError, zipfile.BadZipFile):
        files = {}
    with _lock:
        _zip_cache[path] = (stamp, files)
    return files


def current_theme(document: dict[str, Any]) -> str:
    theme = document.get("icon_theme")
    return theme if isinstance(theme, str) and theme else FALLBACK_THEME


def icon_bytes(name: str, theme: str) -> bytes | None:
    """Файл иконки из темы, затем из темы по умолчанию; None - нет такого файла."""
    if not name or "/" in name or "\\" in name:
        return None
    data = _theme_files(theme).get(name)
    if data is None and theme != FALLBACK_THEME:
        data = _theme_files(FALLBACK_THEME).get(name)
    return data


def icon_text(name: str, theme: str) -> str | None:
    data = icon_bytes(name, theme)
    return data.decode("utf-8", "replace") if data is not None else None


def thumbnail_layout(theme: str) -> dict[str, Any]:
    """Рамка миниатюр из theme.json темы (без отката на flat), битые значения - по умолчанию."""
    layout = dict(DEFAULT_LAYOUT)
    raw = _theme_files(theme).get("theme.json")
    try:
        section = json.loads(raw).get("thumbnail") if raw else None
    except (ValueError, AttributeError):
        section = None
    if not isinstance(section, dict):
        return layout
    for key in ("viewBox", "hole"):
        value = section.get(key)
        if (isinstance(value, (list, tuple)) and len(value) == 4
                and all(isinstance(v, (int, float)) and not isinstance(v, bool) for v in value)
                and value[2] > 0 and value[3] > 0):
            layout[key] = [float(v) for v in value]
    for key in ("overlay", "underlay"):
        if key not in section:
            continue
        value = section.get(key)
        if value is None:
            layout[key] = None
        elif isinstance(value, str) and value and "/" not in value and "\\" not in value:
            layout[key] = value
    return layout


def thumbnail_theme(theme: str, style: str) -> dict[str, Any]:
    """Оформление миниатюр для браузера: стиль, геометрия и картинки рамки (data-URL)."""
    layout = thumbnail_layout(theme)
    out: dict[str, Any] = {"style": style}
    for key in ("viewBox", "hole"):
        if not all(math.isfinite(v) for v in layout[key]):
            return {"style": "plain"}
        out[key] = layout[key]
    for key in ("underlay", "overlay"):
        out[key] = None
        filename = layout.get(key)
        if not filename:
            continue
        data = icon_bytes(filename, theme)
        mime = mimetypes.guess_type(filename)[0] or ""
        if data is None or not mime.startswith("image/"):
            continue
        if key == "overlay" and mime == "image/svg+xml":
            # Рамка растягивается без полей, независимо от пропорций viewBox (как у клиента).
            try:
                root = ElementTree.fromstring(data)
            except ElementTree.ParseError:
                continue
            root.set("preserveAspectRatio", "none")
            data = ElementTree.tostring(root, encoding="utf-8")
        out[key] = f"data:{mime};base64,{base64.b64encode(data).decode('ascii')}"
    return out
