"""Ключ ядра для Recovery. В готовой программе он входит в скомпилированный модуль."""

import base64
import hashlib
import os
import sys
import tempfile
from functools import lru_cache
from pathlib import Path

from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey

from core.nodes.transport import node_certificate

DEFAULT_PORT = 8810


def builder_key_path() -> Path:
    """Постоянный ключ сборщика вне build, dist и временного дерева RPM."""
    explicit = os.environ.get("DNO_RECOVERY_KEY_FILE")
    if explicit:
        return Path(explicit).resolve(strict=True)
    data = Path(os.environ["LOCALAPPDATA"]) if os.name == "nt" else Path(
        os.environ.get("XDG_DATA_HOME", Path.home() / ".local/share")
    )
    return data / "dno-tool" / "builder" / "identity.key"


def builder_seed() -> bytes:
    """Импорт прежнего ключа без замены существующей пары, в том числе при гонке сборок."""
    from core.secrets import encode_key, read_key

    path = builder_key_path()
    if os.environ.get("DNO_RECOVERY_KEY_FILE"):
        return read_key(path)
    legacy = Path(__file__).resolve().parents[2] / "build/recovery/identity.key"
    old = read_key(legacy) if legacy.is_file() else None
    if not path.exists():
        manifest = legacy.parents[2] / "dist/recovery/manifest.json"
        if old is None and manifest.exists():
            raise RuntimeError("Не найден прежний ключ сборщика Recovery. Восстановите identity.key "
                               "или укажите DNO_RECOVERY_KEY_FILE.")
        path.parent.mkdir(parents=True, mode=0o700, exist_ok=True)
        data = encode_key(old or os.urandom(32), dpapi_scope="user")
        with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as temp:
            temp.write(data.encode("ascii"))
        try:
            os.link(temp.name, path)
        except FileExistsError:
            pass
        finally:
            Path(temp.name).unlink(missing_ok=True)
    raw = read_key(path)
    if old is not None and old != raw:
        raise RuntimeError("Разные ключи Recovery в build и профиле. Укажите DNO_RECOVERY_KEY_FILE явно.")
    return raw


@lru_cache(maxsize=1)
def private_key() -> Ed25519PrivateKey:
    if getattr(sys, "frozen", False):
        from _recovery_identity import PRIVATE_KEY

        raw = PRIVATE_KEY
    else:
        raw = builder_seed()
    return Ed25519PrivateKey.from_private_bytes(raw)


def public_certificate() -> str:
    """Открытый ключ в сертификате X.509, который читает ssl в initramfs."""
    der = node_certificate(private_key()).public_bytes(serialization.Encoding.DER)
    return base64.b64encode(der).decode("ascii")


def fingerprint() -> str:
    """Отпечаток публичного сертификата для сравнения сборок."""
    return hashlib.sha256(base64.b64decode(public_certificate())).hexdigest()


def stage_identity(directory: Path) -> None:
    """Временный исходник только на время компиляции PyInstaller или Nuitka."""
    from core.security import write_private_file
    from core.setup import recovery_image

    if recovery_image.BUILDER and recovery_image.BUILDER != fingerprint():
        raise RuntimeError("Профиль USB создан для другого ключа ядра. Пересоберите Recovery этим сборщиком.")
    expected = os.environ.get("DNO_RECOVERY_EXPECTED")
    if expected and expected != fingerprint():
        raise RuntimeError("Отпечаток сборщика RPM отличается от отпечатка Windows")
    write_private_file(
        directory / "_recovery_identity.py",
        f"PRIVATE_KEY = {private_key().private_bytes_raw()!r}\n"
        f"SHA256 = {recovery_image.SHA256!r}\n"
        f"AGENT_CERT_DER = {recovery_image.AGENT_CERT_DER!r}\n",
    )
    print("Recovery, отпечаток ядра:", fingerprint())


if __name__ == "__main__":
    # Для USB профиль создаётся на стороне сборки программы до упаковки носителя.
    from core.hosts.clone.remote_clone import write_recovery_conf

    if len(sys.argv) != 2:
        raise SystemExit("python -m core.setup.recovery_keys <recovery.conf>")
    write_recovery_conf(sys.argv[1], dict(peer="", port=DEFAULT_PORT, public_key_cert=public_certificate()))
