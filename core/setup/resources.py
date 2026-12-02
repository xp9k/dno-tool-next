"""Файлы мастера в составе ядра (RPM для хостов)."""

from __future__ import annotations

import sys
from pathlib import Path


def asset_path(name: str) -> Path:
    """Файл из core/setup/assets: рядом с модулем или внутри сборки PyInstaller."""
    for path in (
        Path(__file__).with_name("assets") / name,
        Path(getattr(sys, "_MEIPASS", ".")) / "core" / "setup" / "assets" / name,
    ):
        if path.is_file():
            return path
    raise FileNotFoundError(name)
