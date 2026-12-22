"""Команды установки и обслуживания DNO Recovery."""

from typing import Annotated, Literal

from pydantic import BaseModel, ConfigDict, Field

IMAGE_MODE = "recovery"
ISO_PERCENT = "percent"
# Экран хоста (core/hosts/screen.py): на порту VNC хоста в разное время отвечают kmsvnc системы, консоль
# DNO Recovery и экран установщика ISO, все по TLS с ключом ядра. Окно VNC подключается туннелем ядра
# (source=SCREEN_SOURCE) и видит то, что сейчас на хосте; что именно, говорит имя экрана в ServerInit.
SCREEN_SOURCE = "screen"
CONSOLE_DESKTOP = "DNO Recovery"
INSTALLER_DESKTOP = "DNO Install"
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


class RecoveryCopy(BaseModel):
    """Копия настроек GRUB: система (пусто - хост в системе) и номер копии."""

    model_config = ConfigDict(extra="forbid", strict=True)
    system: str = Field(max_length=300)
    id: str = Field(pattern=r"^\d{4,}-\d{8}-\d{6}$", max_length=64)


class RecoveryCleanRequest(BaseModel):
    """Что удалить на хосте (POST /partitions/recovery-storage/{iid}): называется каждый файл, который пользователь
    видел в списке, поэтому появившееся позже не удаляется."""

    model_config = ConfigDict(extra="forbid", strict=True)
    logs: list[Annotated[str, Field(min_length=1, max_length=255)]] = Field(default=[], max_length=500)
    previous: str = Field(default="", max_length=64)
    grub: list[RecoveryCopy] = Field(default=[], max_length=500)
    confirm: bool = False


class RecoveryJobsCleanRequest(BaseModel):
    """Удаление записей заданий хоста с их журналами на сервере (POST /partitions/jobs/clean)."""

    model_config = ConfigDict(extra="forbid", strict=True)
    iid: str
    ids: list[Annotated[str, Field(min_length=1, max_length=64)]] = Field(min_length=1, max_length=500)
    confirm: bool = False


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
