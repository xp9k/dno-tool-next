"""Токен доступа локальных клиентов."""

from __future__ import annotations

import hmac
import os
import secrets
from pathlib import Path


def new_token() -> str:
    """32 случайных байта в base64url."""
    return secrets.token_urlsafe(32)


def write_private_file(path: Path, text: str) -> None:
    """Записать файл с правами только для владельца, атомарной заменой.

    На POSIX файл создаётся с режимом 0600 до записи содержимого. На Windows права
    наследуются от профиля пользователя, куда другие пользователи доступа не имеют.
    """
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_name(f".{path.name}.{os.getpid()}.tmp")
    fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    try:
        os.write(fd, text.encode("utf-8"))
        os.fsync(fd)
    finally:
        os.close(fd)
    if os.name != "nt":
        os.chmod(tmp, 0o600)
    os.replace(tmp, path)


def token_matches(expected: str, presented: str | None) -> bool:
    """Сравнение за постоянное время."""
    if not presented:
        return False
    return hmac.compare_digest(expected.encode("utf-8"), presented.encode("utf-8"))


def bearer_token(header: str | None) -> str | None:
    """Достать токен из заголовка `Authorization: Bearer <токен>`."""
    if not header:
        return None
    scheme, _, value = header.partition(" ")
    if scheme.lower() != "bearer":
        return None
    return value.strip() or None
