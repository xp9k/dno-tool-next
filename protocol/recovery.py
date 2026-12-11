"""Команды установки и обслуживания DNO Recovery."""

from typing import Literal

from pydantic import BaseModel, ConfigDict, Field

IMAGE_MODE = "recovery"
ISO_PERCENT = "percent"
SCREEN_PORT = 8811
SCREEN_SOURCE = "recovery"


class RecoveryTarget(BaseModel):
    """Результат проверки ESP для массовой установки встроенного образа."""

    model_config = ConfigDict(extra="forbid", strict=True)
    device: str
    partuuid: str
    fstype: str
    free: int
    required: int
    current: bool
    boot_only: bool
    reason: str


class RecoveryRequest(BaseModel):
    model_config = ConfigDict(extra="forbid", strict=True)
    run_id: str
    iid: str
    action: Literal[
        "recovery_status",
        "recovery_install",
        "recovery_remove",
        "recovery_rollback",
        "recovery_pair",
        "recovery_connect",
        "recovery_iso",
    ]
    confirm: bool = False
    # Установка без пути берёт проверенный UKI из сборки ядра. Для ISO путь обязателен.
    path: str | None = None
    esp_partuuid: str | None = Field(default=None, min_length=1, max_length=64)
    boot_only: bool = False
