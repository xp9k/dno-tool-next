"""Профиль на ESP и одноразовый вход оператора."""

from __future__ import annotations

import time
from pathlib import Path
from typing import Any

import remote_clone as host

from journal import record


def load_profile(path: Path, installed: bool) -> dict[str, Any]:
    """Однократно потребляем разрешение BootNext. Сеть и сертификат остаются на ESP."""
    cfg = host.read_recovery_conf(path)
    expires = cfg.pop("expires")
    stamp = cfg.pop("rtc", 0)
    if installed and expires:
        host.write_recovery_conf(path, cfg)
        cfg["automatic"] = bool(cfg["peer"] and operator_boot(expires, stamp))
    return cfg


def operator_boot(expires: int, stamp: int) -> bool:
    """Загрузка по запросу оператора: с записи запроса прошло не больше 10 минут.

    Время считается по аппаратным часам (stamp - их показание при запросе): время системы
    после перезагрузки расходится с ним на часовой пояс, если система держит часы в местном времени.
    Без показания (запрос старой версии или часов нет) - по времени системы, как раньше.
    """
    now = host.rtc_seconds()
    elapsed = now - stamp if stamp and now else time.time() - (expires - 600)
    if -60 <= elapsed < 600:
        return True
    record(f"Запрос оператора устарел ({int(elapsed)} с): открыто обычное меню")
    return False


def boot_request() -> dict[str, Any]:
    """Только ESP текущей загрузки. У USB прошивка может не указать раздел в BootCurrent."""
    info = host.efi_inspect()
    entry = next((e for e in info["entries"] if e["num"] == info["current"]), None)
    installed = bool(entry and entry["label"] == host.RECOVERY_LABEL
                     and entry["file"].lower() == host.RECOVERY_EFI.lower())
    device = entry["device"] if entry else ""
    if not device:
        var = Path(host.EFIVARS) / "LoaderDevicePartUUID-4a67b082-0a4c-41cf-b6c7-440b29bb8c4f"
        if var.is_file():
            uuid = var.read_bytes()[4:].decode("utf-16-le").rstrip("\0").lower()
            matches = [n["path"] for n in host.lsblk_nodes() if uuid and n["partuuid"] == uuid]
            if len(matches) == 1:
                device = matches[0]
    if not device:
        record("Прошивка не указала раздел, с которого загружен Recovery: ключа ядра нет")
        return {}
    # Установленный Recovery держит профиль в EFI/DNO, и при загрузке из меню прошивки не записью
    # «DNO Recovery» тоже; однократный вход оператора потребляется только у записи «DNO Recovery».
    # EFI/BOOT - профиль загрузочного USB.
    for folder in ("EFI/DNO", "EFI/BOOT"):
        try:
            profile = read_profile(device, installed and folder == "EFI/DNO", folder)
        except Exception as error:
            record(f"{folder}/{host.RECOVERY_CONF} на {device}: {error}")
            continue
        if profile:
            return profile
    record(f"На {device} нет EFI/DNO/{host.RECOVERY_CONF}: ключа ядра нет")
    return {}


def read_profile(device: str, installed: bool, folder: str) -> dict[str, Any]:
    """Профиль folder/recovery.conf раздела EFI; installed - запись разрешена (однократный вход потребляется)."""
    top = Path("/run/esp")
    top.mkdir(exist_ok=True)
    flags = "nodev,noexec,nosuid" + ("" if installed else ",ro")
    host.run(["mount", "-t", "vfat", "-o", flags, device, str(top)])
    try:
        path = top / folder / host.RECOVERY_CONF
        return load_profile(path, installed) if path.is_file() else {}
    finally:
        host.run(["umount", str(top)])
