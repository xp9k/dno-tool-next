"""Маршруты ключей SSH: ключ по умолчанию, хранилище ключей ядра, разбор и создание по содержимому."""

from __future__ import annotations

from typing import TYPE_CHECKING

from fastapi import FastAPI

from protocol import API_PREFIX
from protocol.models import SshKeyContent, SshKeyGenerate, SshKeyName

if TYPE_CHECKING:
    from core.runtime import CoreRuntime


def register_key_routes(app: FastAPI, runtime: "CoreRuntime", auth: list) -> None:
    from core.services import ssh_keys

    @app.put(f"{API_PREFIX}/ssh/keys-default", dependencies=auth)
    def ssh_default_key(body: SshKeyName) -> dict:
        result = runtime.set_default_key(body.name)
        runtime.hub.publish("core_keys.changed", {})
        return result

    @app.post(f"{API_PREFIX}/ssh/key-info", dependencies=auth)
    def ssh_key_info(body: SshKeyContent) -> dict:
        return ssh_keys.key_info(body.private, body.public)

    @app.post(f"{API_PREFIX}/ssh/keygen", dependencies=auth)
    def ssh_keygen(body: SshKeyGenerate) -> dict:
        return ssh_keys.generate_in_memory(body.key_type)

    @app.get(f"{API_PREFIX}/ssh/core-keys", dependencies=auth)
    def core_keys() -> dict:
        return runtime.core_keys()

    @app.post(f"{API_PREFIX}/ssh/core-keys", dependencies=auth)
    def core_keys_import(body: SshKeyContent) -> dict:
        return runtime.import_core_key(body.name, body.private)

    @app.delete(f"{API_PREFIX}/ssh/core-keys/{{name}}", dependencies=auth)
    def core_keys_delete(name: str) -> dict:
        from core.errors import Invalid

        if not ssh_keys.uses_core_store():
            raise Invalid("Хранилище ключей ядра есть только при работе с системными данными")
        removed = ssh_keys.delete_key(name)
        runtime.hub.publish("core_keys.changed", {})
        return {"removed": removed}

    @app.put(f"{API_PREFIX}/ssh/core-keys-default", dependencies=auth)
    def core_keys_default(body: SshKeyName) -> dict:
        from core.errors import Invalid

        if not ssh_keys.uses_core_store():
            raise Invalid("Хранилище ключей ядра есть только при работе с системными данными")
        result = runtime.set_default_key(body.name)
        runtime.hub.publish("core_keys.changed", {})
        return result
