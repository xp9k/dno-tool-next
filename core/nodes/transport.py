"""Транспорт нод: TLS 1.3, сертификат ноды из её ключа, доверие только закреплённому ключу.

Сертификат ноды строится из её ключа Ed25519 детерминированно (подпись Ed25519
детерминирована, поля фиксированы), поэтому при каждом запуске он один и тот же.
Клиент получает его один раз (рукопожатие TLS без HTTP), сверяет открытый ключ с
ключом из ключа доступа и дальше подключается с этим сертификатом как единственным
доверенным: подмену отклоняет OpenSSL до отправки данных. Так проверка работает
одинаково для HTTP (`httpx`) и WebSocket (`websockets`) без вмешательства в их
внутренности. Центр сертификации и имя хоста доверие не задают.
"""

from __future__ import annotations

import datetime
import hashlib
import hmac
import ipaddress
import socket
import ssl
import tempfile
import threading
from pathlib import Path
from typing import Any

from cryptography import x509
from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey, Ed25519PublicKey
from cryptography.x509.oid import NameOID

from core.nodes.crypto import public_key_from_base64, public_key_to_base64

CERT_NAME = "dno-tool node"
_NOT_BEFORE = datetime.datetime(2020, 1, 1, tzinfo=datetime.timezone.utc)
_NOT_AFTER = datetime.datetime(9999, 12, 31, 23, 59, 59, tzinfo=datetime.timezone.utc)


def node_base_url(host: str, port: int, scheme: str = "https") -> str:
    """HTTPS (или WSS) authority узла, включая литерал IPv6."""
    host = host.strip()
    if host.startswith("[") and host.endswith("]"):
        host = host[1:-1]
    if not host or any(char in host for char in "/?#@\\[]") or any(char.isspace() for char in host):
        raise ValueError("Ожидается имя хоста или IP без схемы и пути")
    if ":" in host:
        ipaddress.IPv6Address(host)
    authority = f"[{host}]" if ":" in host else host
    return f"{scheme}://{authority}:{port}"


def node_certificate(private_key: Ed25519PrivateKey) -> x509.Certificate:
    """Самоподписанный сертификат ноды; для одного ключа всегда одинаковый."""
    raw = private_key.public_key().public_bytes(serialization.Encoding.Raw, serialization.PublicFormat.Raw)
    name = x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, CERT_NAME)])
    serial = (int.from_bytes(hashlib.sha256(raw).digest()[:16], "big") >> 1) or 1
    return (
        x509.CertificateBuilder()
        .subject_name(name)
        .issuer_name(name)
        .public_key(private_key.public_key())
        .serial_number(serial)
        .not_valid_before(_NOT_BEFORE)
        .not_valid_after(_NOT_AFTER)
        .add_extension(x509.BasicConstraints(ca=False, path_length=None), critical=True)
        .sign(private_key, algorithm=None)
    )


def load_node_tls(config: Any, private_key: Ed25519PrivateKey) -> ssl.SSLContext:
    """Передать сертификат и ключ uvicorn; временные PEM удаляются до запуска сервера."""
    with tempfile.TemporaryDirectory(prefix="dno-node-tls-") as directory:
        key_path = Path(directory) / "key.pem"
        cert_path = Path(directory) / "cert.pem"
        # Каталог tempfile закрыт для других пользователей на POSIX.
        key_path.touch(mode=0o600)
        key_path.write_bytes(private_key.private_bytes(serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8,
                                                       serialization.NoEncryption()))
        cert_path.write_bytes(node_certificate(private_key).public_bytes(serialization.Encoding.PEM))
        config.ssl_keyfile = str(key_path)
        config.ssl_certfile = str(cert_path)
        config.load()
        config.ssl.minimum_version = ssl.TLSVersion.TLSv1_3
        return config.ssl


def fetch_certificate(host: str, port: int, timeout: float = 5.0) -> bytes:
    """DER сертификата ноды по рукопожатию TLS без проверки и без HTTP (только для сверки ключа)."""
    node_base_url(host, port)
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    context.check_hostname = False
    context.verify_mode = ssl.CERT_NONE
    context.minimum_version = ssl.TLSVersion.TLSv1_3
    with socket.create_connection((host.strip().strip("[]"), port), timeout=timeout) as raw:
        with context.wrap_socket(raw) as tls:
            der = tls.getpeercert(binary_form=True)
    if not der:
        raise ValueError("Нода не предъявила сертификат")
    return der


def check_certificate(der: bytes, pubkey: str) -> None:
    """Сертификат принадлежит закреплённому ключу: открытый ключ совпадает, подпись своя."""
    certificate = x509.load_der_x509_certificate(der)
    key = certificate.public_key()
    if not isinstance(key, Ed25519PublicKey):
        raise ValueError("Сертификат ноды не на ключе Ed25519")
    expected = public_key_to_base64(public_key_from_base64(pubkey))
    if not hmac.compare_digest(public_key_to_base64(key), expected):
        raise ValueError("Ключ TLS не совпадает с доверенным ключом ноды")
    key.verify(certificate.signature, certificate.tbs_certificate_bytes)
    now = datetime.datetime.now(datetime.timezone.utc)
    if not certificate.not_valid_before_utc <= now <= certificate.not_valid_after_utc:
        raise ValueError("Сертификат ноды вне срока действия")


def pinned_context(der: bytes) -> ssl.SSLContext:
    """Клиентский TLS 1.3 с единственным доверенным сертификатом (имя хоста не проверяется)."""
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    context.minimum_version = ssl.TLSVersion.TLSv1_3
    context.check_hostname = False
    context.verify_mode = ssl.CERT_REQUIRED
    context.load_verify_locations(cadata=der)
    return context


class NodeTrust:
    """Сверенные сертификаты нод по (адрес, порт, ключ): сверка - один раз за запуск."""

    def __init__(self) -> None:
        self._lock = threading.Lock()
        self._contexts: dict[tuple[str, int, str], ssl.SSLContext] = {}

    def context(self, host: str, port: int, pubkey: str, timeout: float = 5.0) -> ssl.SSLContext:
        key = (host, port, pubkey)
        with self._lock:
            context = self._contexts.get(key)
        if context is not None:
            return context
        der = fetch_certificate(host, port, timeout)
        check_certificate(der, pubkey)
        context = pinned_context(der)
        with self._lock:
            self._contexts[key] = context
        return context

    def forget(self, host: str, port: int, pubkey: str) -> None:
        """Сертификат не прошёл проверку при подключении: при следующем - сверка заново."""
        with self._lock:
            self._contexts.pop((host, port, pubkey), None)


def http_client(context: ssl.SSLContext, base_url: str, timeout: float = 10.0) -> Any:
    """HTTP-клиент ноды: только закреплённый TLS, без прокси окружения и без перенаправлений."""
    import httpx

    return httpx.Client(base_url=base_url, verify=context, trust_env=False, follow_redirects=False, timeout=timeout)
