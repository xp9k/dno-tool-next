"""Ошибки ядра с машинным кодом и HTTP-статусом для ответа API."""

from __future__ import annotations


class CoreError(Exception):
    """Базовая ошибка: `message` безопасен для показа пользователю."""

    code = "internal"
    status = 500

    def __init__(self, message: str) -> None:
        super().__init__(message)
        self.message = message

    def details(self) -> dict:
        """Дополнительные поля ответа (без секретов)."""
        return {}


class Unauthorized(CoreError):
    code = "unauthorized"
    status = 401


class NotFound(CoreError):
    code = "not_found"
    status = 404


class Forbidden(CoreError):
    code = "forbidden"
    status = 403


class Invalid(CoreError):
    code = "invalid"
    status = 422


class Conflict(CoreError):
    """Ревизия не совпала: клиент должен перечитать снимок."""

    code = "conflict"
    status = 409

    def __init__(self, message: str, revision: int) -> None:
        super().__init__(message)
        self.revision = revision

    def details(self) -> dict:
        return {"revision": self.revision}


class StorageError(CoreError):
    """Файл не записан; данные в памяти остались прежними."""

    code = "storage"
    status = 500


class DataLocked(CoreError):
    """Каталог данных пользователя уже открыт другим ядром (например, ядро программы без службы)."""

    code = "data_locked"
    status = 409


class Busy(CoreError):
    """Операция уже выполняется (например, задание на хостах)."""

    code = "busy"
    status = 409
