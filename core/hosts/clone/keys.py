"""Временный ключ прямой передачи: пара ed25519 только в памяти ядра."""

from __future__ import annotations

import datetime


def generate() -> tuple[bytes, str]:
    """(закрытый ключ OpenSSH, открытый ключ строкой "ssh-ed25519 AAAA...")."""
    from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey
    from cryptography.hazmat.primitives.serialization import Encoding, NoEncryption, PrivateFormat, PublicFormat

    key = Ed25519PrivateKey.generate()
    private = key.private_bytes(Encoding.PEM, PrivateFormat.OpenSSH, NoEncryption())
    public = key.public_key().public_bytes(Encoding.OpenSSH, PublicFormat.OpenSSH).decode("ascii")
    return private, public


def expiry(hours: float, openssh: str) -> str:
    """Срок ключа для authorized_keys (OpenSSH 8.2+), иначе пустая строка."""
    try:
        major, minor = (int(part) for part in (openssh or "0.0").split(".")[:2])
    except ValueError:
        return ""
    if (major, minor) < (8, 2):
        return ""
    moment = datetime.datetime.now(datetime.timezone.utc) + datetime.timedelta(hours=hours)
    return moment.strftime("%Y%m%d%H%M%SZ")
