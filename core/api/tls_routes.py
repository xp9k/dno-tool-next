"""Маршруты ключа TLS ядра (/tls-key*). Запись и экспорт - только с правами машины (core/api/policy.py)."""

from __future__ import annotations

from typing import TYPE_CHECKING

from fastapi import FastAPI

from core.tls_key import EXPORT_NAME, recovery_conf
from protocol import API_PREFIX
from protocol.models import TlsKeyExport, TlsKeyImport

if TYPE_CHECKING:
    from core.runtime import CoreRuntime


def register_tls_routes(app: FastAPI, runtime: "CoreRuntime", auth: list) -> None:
    key = runtime.tls_key

    @app.get(f"{API_PREFIX}/tls-key", dependencies=auth)
    def tls_key_info() -> dict:
        return key.info()

    @app.post(f"{API_PREFIX}/tls-key/generate", dependencies=auth)
    def tls_key_generate() -> dict:
        key.generate()
        return key.info()

    @app.post(f"{API_PREFIX}/tls-key/import", dependencies=auth)
    def tls_key_import(body: TlsKeyImport) -> dict:
        key.import_pem(body.content, body.password)
        return key.info()

    @app.post(f"{API_PREFIX}/tls-key/export", dependencies=auth)
    def tls_key_export(body: TlsKeyExport) -> dict:
        return {"name": EXPORT_NAME, "content": key.export_pem(body.password)}

    @app.post(f"{API_PREFIX}/tls-key/reset", dependencies=auth)
    def tls_key_reset() -> dict:
        key.reset()
        return key.info()

    @app.get(f"{API_PREFIX}/tls-key/recovery-conf", dependencies=auth)
    def tls_key_recovery_conf() -> dict:
        """Профиль флешки: адрес ядра подставляется, только если у машины он один."""
        addresses = runtime.agents.local_addresses()
        address = addresses[0] if len(addresses) == 1 else ""
        return {"name": "recovery.conf", "address": address,
                "content": recovery_conf(key, runtime.recovery_listener.config().port, address)}
