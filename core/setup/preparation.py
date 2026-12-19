"""Подготовка на машине оператора до удалённой установки: ключи Veyon, локальные пакеты KRFB."""

from __future__ import annotations

import os
import re
import shutil
import sys
from typing import Any, Callable

from core.veyon.service import keys_root

KEY_NAME_RE = re.compile(r"[A-Za-z0-9_][A-Za-z0-9_.\-]{0,127}")


def read_auth_key(name: str, key_type: str) -> str:
    """Ровно существующий ключ с этим именем, без экспорта и подстановки другого."""
    if key_type not in ("private", "public") or not KEY_NAME_RE.fullmatch(name or ""):
        raise ValueError("Недопустимое имя или тип ключа Veyon")
    with open(os.path.join(keys_root(), key_type, name, "key"), encoding="utf-8") as stream:
        value = stream.read().strip()
    if not value:
        raise ValueError("Ключ Veyon пуст")
    return value


def prepare_veyon_keys(admin: Any, name: str) -> tuple[str, str]:
    """(открытый, закрытый) ключ Veyon; недостающий открытый извлекается из закрытого."""
    if not KEY_NAME_RE.fullmatch(name or ""):
        raise ValueError("Выберите корректный ключ Veyon на локальном шаге")
    try:
        private = read_auth_key(name, "private")
    except (OSError, ValueError) as error:
        path = os.path.join(keys_root(), "private", name, "key")
        if isinstance(error, FileNotFoundError):
            reason = "файл не найден"
        elif isinstance(error, PermissionError):
            reason = "нет прав на чтение"
        elif isinstance(error, ValueError):
            reason = "файл пуст или имеет неверную кодировку"
        else:
            reason = "ошибка чтения"
        raise RuntimeError(
            f"Закрытый ключ Veyon «{name}» на машине ядра: {reason} ({path}). "
            "Проверьте выбранный ключ на шаге «Veyon»."
        ) from error
    try:
        public = read_auth_key(name, "public")
    except FileNotFoundError:
        if admin is None or not admin.extract_public_key(name).ok:
            raise RuntimeError("Не удалось извлечь открытый ключ Veyon из существующего закрытого") from None
        public = read_auth_key(name, "public")
    return public, private


def local_krfb_packages() -> list[str]:
    """Пакеты KRFB, которых нет на машине оператора (только Linux)."""
    if sys.platform == "win32":
        return []
    missing = []
    if shutil.which("krdc") is None:
        missing.append("krdc")
    if shutil.which("kwriteconfig6") is None and shutil.which("kwriteconfig5") is None:
        missing.append("krfb")
    return missing


def install_local_krfb_tools(packages: list[str], status: Callable[[str], None]) -> tuple[bool, str]:
    """Установка пакетов KRFB на машине оператора с повышением прав."""
    from core.elevation import run_elevated

    manager = next((shutil.which(name) for name in ("dnf", "apt-get") if shutil.which(name)), None)
    if manager is None:
        return False, "Не найден dnf/apt-get"
    status("Установка локальных пакетов: " + ", ".join(packages))
    return run_elevated([manager, "install", "-y", *packages], timeout=900)
