"""Команды установки и обслуживания DNO Recovery."""

from typing import Literal

from pydantic import BaseModel, ConfigDict, Field

IMAGE_MODE = "recovery"
ISO_PERCENT = "percent"
SCREEN_PORT = 8811
SCREEN_SOURCE = "recovery"
# Экран консоли DNO Recovery (recovery/app/screen.py). Туннель с CONSOLE_SOURCE ведёт к консоли, а когда её
# нет (Recovery передал хост установщику ISO), к экрану установщика: одно окно от меню до установки.
CONSOLE_PORT = 8812
CONSOLE_SOURCE = "recovery-console"
# Вид загрузки DNO Recovery (поле boot сеанса): вручную, оператором, для задания.
BOOT_KINDS = ("manual", "operator", "job")
# Состояния записи задания (GET /partitions/jobs, событие partitions.job): идущие и итоговые.
JOB_ACTIVE = ("scheduled", "rebooting", "running")
JOB_FINAL = ("done", "failed", "interrupted", "expired", "cancelled")
# Ход задания в самом Recovery (поле job сеанса) ещё и checking: проверка разметки перед шагами.
JOB_LIVE = ("checking", "running", "done", "failed")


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


class RecoveryJobStep(BaseModel):
    """Шаг задания DNO Recovery: операция очереди редактора разделов."""

    model_config = ConfigDict(extra="forbid", strict=True)
    index: int
    text: str
    state: Literal["pending", "running", "done", "failed"]
    error: str


class RecoveryJob(BaseModel):
    """Запись задания DNO Recovery (GET /partitions/jobs, событие partitions.job)."""

    model_config = ConfigDict(extra="forbid", strict=True)
    id: str
    iid: str
    created: float
    author: str
    state: Literal["scheduled", "rebooting", "running", "done", "failed", "interrupted", "expired", "cancelled"]
    total: int
    step: int
    failed_step: int
    error: str
    finished: float | None
    acknowledged: bool
    boot_before: str
    machine_id: str
    steps: list[RecoveryJobStep] = []
