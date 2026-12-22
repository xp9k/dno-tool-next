"""Ключ TLS ядра: им ядро подтверждает себя экрану и среде хоста.

Один ключ Ed25519 на машину. Его сертификат знают kmsvnc (вход на экран без пароля), DNO Recovery (профиль
recovery.conf) и экран установщика ISO, из него же выводится ключ экрана каждого хоста (core/hosts/screen.py).

Свой ключ - поле `private_key` раздела `[tls]` файла config.conf, защищённое core.secrets. Раздела нет или поле
пустое - действует встроенный ключ сборки (core/setup/recovery_keys.py). Ключ, который не раскрывается, -
ошибка TlsKeyError: молча перейти на встроенный нельзя, хосты настроены на другой.

Раздел машинный: runtime пользователя в службе работает с ключом службы. Код берёт ключ своего runtime через
current(), без runtime (сценарии, тесты модулей) действует встроенный. Действует только один ключ: хосты,
настроенные прежним, ядро не принимают, пока их не настроят заново.
"""

from __future__ import annotations

import base64
import hashlib
import logging
import tempfile
import threading
from collections.abc import Callable
from pathlib import Path
from typing import TYPE_CHECKING, Any

from cryptography.exceptions import UnsupportedAlgorithm
from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey

from core import context, secrets
from core.errors import CoreError, Invalid, StorageError
from core.nodes.crypto import generate_keypair, private_key_from_base64, private_key_to_base64
from core.nodes.transport import node_certificate
from core.setup import recovery_keys
from core.storage.secret_fields import TLS_PRIVATE_KEY, TLS_SECTION

if TYPE_CHECKING:
    from core.storage.settings import SettingsStore

log = logging.getLogger(__name__)

STATE = "tls_key"
FIELD = "private_key"
EXPORT_NAME = "dno-tool-tls-key.pem"
MAX_PEM = 16 * 1024


class TlsKeyError(CoreError, OSError):
    """Ключ TLS ядра не раскрывается. OSError - подключения обрабатывают её как сбой связи с причиной."""

    code = "tls_key"
    status = 500


def certificate_der(key: Ed25519PrivateKey) -> bytes:
    return node_certificate(key).public_bytes(serialization.Encoding.DER)


def fingerprint_of(key: Ed25519PrivateKey) -> str:
    """SHA-256 сертификата (DER): по нему сравнивают ключи двух ядер."""
    return hashlib.sha256(certificate_der(key)).hexdigest()


def same_key(first: Ed25519PrivateKey, second: Ed25519PrivateKey) -> bool:
    return first.private_bytes_raw() == second.private_bytes_raw()


def parse_pem(content: str, password: str = "") -> Ed25519PrivateKey:
    """Закрытый ключ Ed25519 из PEM (PKCS8), открытого или с паролем."""
    data = (content or "").encode("utf-8")
    if not data.strip() or len(data) > MAX_PEM:
        raise Invalid("Файл не является закрытым ключом PEM")
    encrypted = b"ENCRYPTED" in data
    if encrypted and not password:
        raise Invalid("Файл ключа защищён паролем: укажите пароль")
    try:
        # Пароль к открытому файлу не нужен: cryptography отклонила бы его.
        key = serialization.load_pem_private_key(data, password=password.encode("utf-8") if encrypted else None)
    except (ValueError, TypeError, UnsupportedAlgorithm):
        raise Invalid("Неверный пароль или повреждённый файл ключа" if encrypted
                      else "Файл не является закрытым ключом PEM (PKCS8)") from None
    if not isinstance(key, Ed25519PrivateKey):
        raise Invalid("Нужен ключ Ed25519, в файле ключ другого типа")
    return key


def _from_raw(raw: str) -> Ed25519PrivateKey:
    try:
        return private_key_from_base64(raw)
    except ValueError:
        raise Invalid("Ключ TLS в архиве повреждён") from None


class TlsKey:
    """Ключ одного хранилища настроек (владельца машинных параметров)."""

    def __init__(self, settings: "SettingsStore | None" = None) -> None:
        self._settings = settings
        self._lock = threading.RLock()
        self._cache: tuple[Any, Ed25519PrivateKey | None] | None = None
        # Можно ли менять ключ сейчас: runtime бросает Busy, пока на хостах открыт DNO Recovery.
        self.guard: Callable[[], None] = lambda: None

    # --- Чтение ---------------------------------------------------------------------

    def own(self) -> Ed25519PrivateKey | None:
        """Свой ключ хранилища; None - действует встроенный."""
        if self._settings is None:
            return None
        with self._lock:
            signature = self._settings.signature()
            if self._cache is not None and self._cache[0] == signature:
                return self._cache[1]
            try:
                stored = self._settings.section(TLS_SECTION).get(FIELD)
            except StorageError as error:
                raise TlsKeyError(f"Ключ TLS ядра не читается: {error.message}") from error
            key = None
            if stored:
                try:
                    if not isinstance(stored, str):
                        raise ValueError("не строка")
                    key = private_key_from_base64(
                        secrets.reveal(stored, TLS_PRIVATE_KEY, self._settings.database.box))
                except (secrets.SecretError, ValueError) as error:
                    raise TlsKeyError("Ключ TLS ядра повреждён или зашифрован другим ключом. Импортируйте его "
                                      "заново или верните встроенный") from error
            self._cache = (signature, key)
            return key

    def private_key(self) -> Ed25519PrivateKey:
        """Действующий ключ: свой или встроенный."""
        return self.own() or recovery_keys.private_key()

    def fingerprint(self) -> str:
        return fingerprint_of(self.private_key())

    def info(self) -> dict[str, Any]:
        """Состояние для окна (без ключа)."""
        out: dict[str, Any] = {"custom": True, "fingerprint": "", "error": "",
                               "builtin_fingerprint": recovery_keys.fingerprint()}
        try:
            out["custom"] = self.own() is not None
            out["fingerprint"] = self.fingerprint()
        except TlsKeyError as error:
            out["error"] = error.message
        return out

    def export_raw(self) -> str:
        """Действующий ключ для архива данных (base64); нераскрываемый - пусто."""
        try:
            return private_key_to_base64(self.private_key())
        except TlsKeyError as error:
            log.warning("Ключ TLS ядра не попал в архив: %s", error.message)
            return ""

    def export_pem(self, password: str) -> str:
        """Действующий ключ файлом PEM под паролем: кто знает ключ, открывает экраны хостов без пароля VNC."""
        if not password:
            raise Invalid("Укажите пароль файла ключа")
        return self.private_key().private_bytes(
            serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8,
            serialization.BestAvailableEncryption(password.encode("utf-8"))).decode("ascii")

    # --- Изменение --------------------------------------------------------------------

    def generate(self) -> None:
        self.set(generate_keypair()[0])

    def import_pem(self, content: str, password: str = "") -> None:
        self.set(parse_pem(content, password))

    def check_raw(self, raw: str) -> None:
        """До импорта архива: ключ годен, и его можно сменить сейчас (иначе не меняется ничего)."""
        if not self._is_current(_from_raw(raw)):
            self.guard()

    def import_raw(self, raw: str) -> bool:
        """Ключ из архива данных; False - он уже действует. Импорт пишет настройки в обход хранилища, поэтому
        оно перечитывается."""
        assert self._settings is not None
        self._settings.reload()
        return self.set(_from_raw(raw))

    def set(self, key: Ed25519PrivateKey) -> bool:
        """Сделать ключ действующим; встроенный не записывается: ядро возвращается к нему. False - без изменений."""
        with self._lock:
            if self._is_current(key):
                return False
            if same_key(key, recovery_keys.private_key()):
                self._write("")
            else:
                self._write(private_key_to_base64(key))
        log.info("Ключ TLS ядра изменён, отпечаток %s", fingerprint_of(key))
        return True

    def _is_current(self, key: Ed25519PrivateKey) -> bool:
        try:
            return same_key(key, self.private_key())
        except TlsKeyError:
            return False

    def reset(self) -> None:
        """Вернуть встроенный ключ сборки (в том числе вместо повреждённого)."""
        with self._lock:
            assert self._settings is not None
            if self._settings.section(TLS_SECTION).get(FIELD):
                self._write("")
                log.info("Ключ TLS ядра: возвращён встроенный")

    def _write(self, raw: str) -> None:
        if self._settings is None:
            raise Invalid("Ключ TLS меняется только в работающем ядре")
        self.guard()
        section = self._settings.section(TLS_SECTION)
        section[FIELD] = secrets.protect(raw, TLS_PRIVATE_KEY, self._settings.database.box)
        self._settings.replace_section(TLS_SECTION, section, TLS_SECTION)


def current() -> TlsKey:
    """Ключ runtime, в контексте которого идёт работа."""
    return context.current().state(STATE, TlsKey)


def private_key() -> Ed25519PrivateKey:
    return current().private_key()


def public_certificate() -> str:
    """Открытый ключ ядра для хоста: сертификат X.509 (DER в Base64), его читает ssl в initramfs."""
    return base64.b64encode(certificate_der(private_key())).decode("ascii")


def recovery_conf(key: TlsKey, port: int, address: str = "") -> str:
    """Профиль recovery.conf для флешки DNO Recovery: сертификат, порт и адрес (если известен) этого ядра."""
    from core.hosts.clone.remote_clone import write_recovery_conf

    cert = base64.b64encode(certificate_der(key.private_key())).decode("ascii")
    with tempfile.TemporaryDirectory(prefix="dno-recovery-conf-") as directory:
        path = Path(directory) / "recovery.conf"
        write_recovery_conf(str(path), dict(peer=address, port=port, public_key_cert=cert))
        return path.read_text(encoding="utf-8")
