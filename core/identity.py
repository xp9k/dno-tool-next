"""Принципал запроса: кто обращается к ядру и на что у него есть права.

Службу обслуживает один процесс. Токен администратора (системный runtime) даёт полные права;
токен пользовательского runtime выдаёт брокер службы по идентичности, проверенной операционной
системой. Заголовки клиента (X-Client-Uid) кому верить, решает принципал: полным правам - как
раньше (uid для файлов), пользовательскому runtime - не верить совсем, его идентичность уже известна.
"""

from __future__ import annotations

from dataclasses import dataclass
from typing import Any

ROLE_ADMIN = "admin"
ROLE_USER = "user"


@dataclass(frozen=True)
class Principal:
    role: str = ROLE_ADMIN
    # Имя для журнала и окна («alice»); у администратора пусто.
    name: str = ""
    # SessionUser (Linux) или WinUser (Windows) пользователя runtime; None - процесс.
    identity: Any = None
    # Можно ли менять параметры машины, веб, ноды и службу (core/storage/machine.py).
    machine_rights: bool = True

    def owner(self, header: str | None) -> Any:
        """Пользователь, от имени которого ядро создаёт файлы по запросу."""
        if self.role == ROLE_USER:
            return self.identity
        from core import session_user

        return session_user.from_header(header)


ADMIN = Principal()


def identity_key(identity: Any) -> str:
    """Ключ пользователя в реестре runtime: uid в Linux, SID в Windows."""
    sid = getattr(identity, "sid", None)
    if sid:
        return f"sid:{sid}"
    uid = getattr(identity, "uid", None)
    if uid is not None:
        return f"uid:{uid}"
    return f"user:{getattr(identity, 'name', '') or 'process'}"


def identity_name(identity: Any) -> str:
    return str(getattr(identity, "name", "") or "")
