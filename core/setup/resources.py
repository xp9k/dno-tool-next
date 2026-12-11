"""Пакеты и образ Recovery для установки на хосты."""

from __future__ import annotations

import sys
from pathlib import Path

from protocol.paths import program_dir


def setup_assets(directory: Path) -> Path:
    """Каталог файлов установки рядом с исполняемым файлом ядра."""
    return directory / "assets" / "setup"


def asset_path(name: str) -> Path:
    """Путь без проверки наличия файла до первого обращения к нему."""
    if getattr(sys, "frozen", False):
        return setup_assets(program_dir()) / name
    return Path(__file__).with_name("assets") / name
