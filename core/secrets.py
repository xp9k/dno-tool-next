"""Защита паролей и секретов: один алгоритм и один API для всего ядра.

Обратимые секреты (пароли связок, секреты нод, пароль LDAP, пароли камер, секреты
инструментов) хранятся как base64(nonce|шифротекст|тег): AES-256-GCM, случайный nonce,
назначение поля (`purpose`) - дополнительные данные AEAD, поэтому значение одного поля
нельзя подставить в другое. Какие поля секретные, задаёт core/storage/secret_fields.py;
ключ - у хранилища (`<данные>/core/secret.key`), в архиве экспорта - из пароля экспорта.

Пароли входа (локальные пользователи веб-сервера) не расшифровываются: хранится
`scrypt$n$r$p$соль$хэш` (параметры нужны для проверки).

Маска `********` во всех API значит «оставить прежнее значение», пустая строка -
«удалить».
"""

from __future__ import annotations

import base64
import contextlib
import contextvars
import hashlib
import hmac
import logging
import os
import secrets as _random
import threading
from collections.abc import Iterator
from pathlib import Path
from typing import Any

from cryptography.hazmat.primitives.ciphers.aead import AESGCM

from core.errors import CoreError

log = logging.getLogger(__name__)

SECRET_MASK = "********"
HASH_ALGORITHM = "scrypt"
_NONCE = 12
_KEY_SIZE = 32
# scrypt: около 50 мс на проверку пароля, 16 МиБ памяти.
_SCRYPT_N, _SCRYPT_R, _SCRYPT_P = 2**14, 8, 1


class SecretError(CoreError):
    """Секрет не раскрывается: повреждён или зашифрован другим ключом."""

    code = "secret"
    status = 500


class SecretBox:
    """Шифрование и расшифровка одним ключом."""

    def __init__(self, key: bytes) -> None:
        if len(key) != _KEY_SIZE:
            raise ValueError("Ключ секретов - 32 байта")
        self._aead = AESGCM(key)

    def protect(self, plain: str, purpose: str) -> str:
        """Открытое значение -> строка хранения; пустое остаётся пустым."""
        if not plain:
            return ""
        nonce = os.urandom(_NONCE)
        blob = nonce + self._aead.encrypt(nonce, plain.encode("utf-8"), purpose.encode("utf-8"))
        return base64.b64encode(blob).decode("ascii")

    def reveal(self, stored: str, purpose: str) -> str:
        """Строка хранения -> открытое значение; пустое остаётся пустым."""
        if not stored:
            return ""
        try:
            blob = base64.b64decode(stored, validate=True)
        except (ValueError, TypeError):
            raise SecretError(f"Секрет «{purpose}» повреждён") from None
        if len(blob) <= _NONCE + 16:
            raise SecretError(f"Секрет «{purpose}» повреждён")
        try:
            plain = self._aead.decrypt(blob[:_NONCE], blob[_NONCE:], purpose.encode("utf-8"))
        except Exception as exc:  # noqa: BLE001 - InvalidTag и повреждённые данные
            raise SecretError(f"Секрет «{purpose}» повреждён или зашифрован другим ключом") from exc
        return plain.decode("utf-8")

    def rewrap(self, stored: str, purpose: str, target: "SecretBox") -> str:
        """Перешифровать значение другим ключом (экспорт и импорт)."""
        return target.protect(self.reveal(stored, purpose), purpose)


# --- Ключ хранилища ----------------------------------------------------------------

_lock = threading.Lock()
_box: SecretBox | None = None
# Ящик runtime, в чьём контексте идёт работа (в одном процессе службы несколько runtime с разными
# ключами): перекрывает общий ящик процесса.
_bound: contextvars.ContextVar[SecretBox | None] = contextvars.ContextVar("dno_secret_box", default=None)


def load_box(key_file: Path, *, dpapi_scope: str | None = None) -> SecretBox:
    """Ящик по ключу из файла (создаётся, если файла нет) без изменения общего ящика процесса."""
    return SecretBox(load_or_create_key(key_file, dpapi_scope=dpapi_scope))


def configure(key_file: Path, *, dpapi_scope: str | None = None) -> None:
    """Загрузить или создать ключ хранилища; вызывается ядром до открытия хранилищ.

    `dpapi_scope` (Windows): "user" - ключ в файле под DPAPI текущего пользователя,
    "machine" - под DPAPI машины. Файл, записанный без DPAPI, читается в любом режиме.
    """
    global _box
    box = load_box(key_file, dpapi_scope=dpapi_scope)
    with _lock:
        _box = box


def configure_key(key: bytes) -> None:
    """Задать ключ напрямую (тесты, временные хранилища)."""
    global _box
    with _lock:
        _box = SecretBox(key)


@contextlib.contextmanager
def bind_box(box: SecretBox) -> Iterator[None]:
    """Работа внутри блока (и потоков с копией контекста) идёт с ящиком этого runtime."""
    token = _bound.set(box)
    try:
        yield
    finally:
        _bound.reset(token)


def store_box() -> SecretBox:
    """Ящик текущего runtime; без привязки - общий ящик процесса, без configure - временный ключ
    процесса (тесты отдельных модулей)."""
    global _box
    bound = _bound.get()
    if bound is not None:
        return bound
    with _lock:
        if _box is None:
            _box = SecretBox(os.urandom(_KEY_SIZE))
        return _box


def read_key(path: Path) -> bytes:
    """Прочитать существующий ключ без создания замены при потере файла."""
    kind, _, data = path.read_text(encoding="ascii").strip().partition(":")
    raw = base64.b64decode(data)
    if kind == "dpapi":
        raw = _dpapi_unprotect(raw)
    elif kind != "raw":
        raise SecretError(f"Файл ключа {path} повреждён")
    if len(raw) != _KEY_SIZE:
        raise SecretError(f"Файл ключа {path} повреждён")
    return raw


def encode_key(raw: bytes, *, dpapi_scope: str | None = None) -> str:
    """Формат файла ключа ядра, в Windows с защитой DPAPI."""
    if len(raw) != _KEY_SIZE:
        raise SecretError("Неверная длина ключа")
    if dpapi_scope and os.name == "nt":
        return "dpapi:" + base64.b64encode(_dpapi_protect(raw, machine=dpapi_scope == "machine")).decode("ascii")
    return "raw:" + base64.b64encode(raw).decode("ascii")


def load_or_create_key(path: Path, *, dpapi_scope: str | None = None) -> bytes:
    path = Path(path)
    if path.exists():
        return read_key(path)
    raw = os.urandom(_KEY_SIZE)
    content = encode_key(raw, dpapi_scope=dpapi_scope)
    from core.security import write_private_file

    path.parent.mkdir(parents=True, exist_ok=True)
    write_private_file(path, content)
    log.info("Создан ключ защиты секретов %s", path)
    return raw


def protect(plain: str, purpose: str, box: SecretBox | None = None) -> str:
    """Защитить значение; `box` - ящик базы хранилища (без него ящик текущего runtime)."""
    return (box or store_box()).protect(plain, purpose)


def reveal(stored: str, purpose: str, box: SecretBox | None = None) -> str:
    return (box or store_box()).reveal(stored, purpose)


def reveal_or_empty(stored: str, purpose: str, box: SecretBox | None = None) -> str:
    """Как reveal, но повреждённое значение даёт пустую строку с записью в журнал."""
    try:
        return reveal(stored, purpose, box)
    except SecretError as exc:
        log.warning("%s", exc.message)
        return ""


def merge_secret(new: Any, old_stored: str, purpose: str, *, max_len: int = 1024,
                 box: SecretBox | None = None) -> str:
    """Правило записи секрета из API: маска или отсутствие - прежний, "" - удалить."""
    if new is None or new == SECRET_MASK:
        return old_stored or ""
    if not isinstance(new, str) or len(new) > max_len:
        from core.errors import Invalid

        raise Invalid(f"{purpose}: ожидается строка до {max_len} символов")
    return protect(new, purpose, box) if new else ""


def public_view(stored: str, purpose: str, box: SecretBox | None = None) -> dict[str, Any]:
    """Что секрета можно показать окну: есть ли он и длина (для маски точками)."""
    if not stored:
        return {"has_password": False, "password_length": 0}
    if is_password_hash(stored):
        return {"has_password": True, "password_length": 0}
    try:
        return {"has_password": True, "password_length": len(reveal(stored, purpose, box))}
    except SecretError:
        return {"has_password": True, "password_length": 0}


def mask(stored: str) -> str:
    """Значение для окна вместо секрета."""
    return SECRET_MASK if stored else ""


# --- Ключ экспорта --------------------------------------------------------------------

def export_box(password: str, salt: bytes) -> SecretBox:
    """Ключ из пароля экспорта (scrypt)."""
    if not password:
        from core.errors import Invalid

        raise Invalid("Пароль экспорта не задан")
    key = hashlib.scrypt(password.encode("utf-8"), salt=salt, n=2**15, r=8, p=1, maxmem=64 * 1024 * 1024,
                         dklen=_KEY_SIZE)
    return SecretBox(key)


def new_salt() -> bytes:
    return os.urandom(16)


# --- Пароли входа -----------------------------------------------------------------

def hash_password(plain: str) -> str:
    salt = os.urandom(16)
    digest = hashlib.scrypt(plain.encode("utf-8"), salt=salt, n=_SCRYPT_N, r=_SCRYPT_R, p=_SCRYPT_P, dklen=32)
    return (f"{HASH_ALGORITHM}${_SCRYPT_N}${_SCRYPT_R}${_SCRYPT_P}$"
            f"{base64.b64encode(salt).decode('ascii')}${base64.b64encode(digest).decode('ascii')}")


def is_password_hash(value: Any) -> bool:
    return isinstance(value, str) and value.startswith(HASH_ALGORITHM + "$") and value.count("$") == 5


def verify_password(plain: str, stored: str) -> bool:
    if not plain or not is_password_hash(stored):
        return False
    try:
        algo, n, r, p, salt, digest = stored.split("$")
        if algo != HASH_ALGORITHM:
            return False
        expected = base64.b64decode(digest)
        actual = hashlib.scrypt(plain.encode("utf-8"), salt=base64.b64decode(salt), n=int(n), r=int(r), p=int(p),
                                dklen=len(expected), maxmem=128 * 1024 * 1024)
    except (ValueError, TypeError):
        return False
    return hmac.compare_digest(actual, expected)


def random_token(nbytes: int = 32) -> str:
    return _random.token_urlsafe(nbytes)


# --- Токены машин -----------------------------------------------------------------

TOKEN_HASH_PREFIX = "sha256$"


def hash_token(token: str) -> str:
    """Хэш случайного токена (агенты хостов): токен длинный и случайный, соль и scrypt не нужны,
    а проверка идёт на каждый отчёт агента."""
    return TOKEN_HASH_PREFIX + hashlib.sha256(token.encode("utf-8")).hexdigest()


def verify_token(token: str, stored: str) -> bool:
    if not token or not isinstance(stored, str) or not stored.startswith(TOKEN_HASH_PREFIX):
        return False
    return hmac.compare_digest(hash_token(token), stored)


# --- DPAPI (Windows) ----------------------------------------------------------------

def _dpapi_call(data: bytes, *, protect_: bool, machine: bool = False) -> bytes:
    import ctypes
    from ctypes import wintypes

    class Blob(ctypes.Structure):
        _fields_ = [("cbData", wintypes.DWORD), ("pbData", ctypes.POINTER(ctypes.c_char))]

    crypt32 = ctypes.windll.crypt32
    kernel32 = ctypes.windll.kernel32
    buffer = ctypes.create_string_buffer(data, len(data))
    source = Blob(len(data), ctypes.cast(buffer, ctypes.POINTER(ctypes.c_char)))
    result = Blob()
    flags = 0x1  # CRYPTPROTECT_UI_FORBIDDEN
    if machine:
        flags |= 0x4  # CRYPTPROTECT_LOCAL_MACHINE
    if protect_:
        ok = crypt32.CryptProtectData(ctypes.byref(source), None, None, None, None, flags, ctypes.byref(result))
    else:
        ok = crypt32.CryptUnprotectData(ctypes.byref(source), None, None, None, None, flags, ctypes.byref(result))
    if not ok:
        raise SecretError("DPAPI не смог обработать ключ секретов (другой пользователь или машина)")
    try:
        return ctypes.string_at(result.pbData, result.cbData)
    finally:
        kernel32.LocalFree(result.pbData)


def _dpapi_protect(data: bytes, *, machine: bool) -> bytes:
    return _dpapi_call(data, protect_=True, machine=machine)


def _dpapi_unprotect(data: bytes) -> bytes:
    if os.name != "nt":
        raise SecretError("Ключ секретов защищён DPAPI Windows")
    return _dpapi_call(data, protect_=False)
