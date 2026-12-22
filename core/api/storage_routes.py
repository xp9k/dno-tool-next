"""Маршруты хранилища: сведения о базе, данные инструментов, перенос данных."""

from __future__ import annotations

from pathlib import Path
from typing import TYPE_CHECKING, Any

from fastapi import FastAPI, Request

from core.errors import Invalid
from core.storage.secret_fields import tls_key_stored
from core.storage.tooldata import public_value
from protocol import API_PREFIX
from protocol.models import CLIENT_ID_HEADER, MigrationRun, MigrationScan, StorageExport, StorageImport, StorageMode, ToolDataPatch

if TYPE_CHECKING:
    from core.runtime import CoreRuntime


def register_storage_routes(app: FastAPI, runtime: "CoreRuntime", auth: list) -> None:
    hub = runtime.storage

    def _owner(request: Request) -> Any:
        """Пользователь, у которого запущен клиент: его профиль - «пользовательские данные» ядра от root."""
        from core import session_user

        return request.app.state.principal.owner(request.headers.get(session_user.CLIENT_UID_HEADER))

    # --- Хранилище ---------------------------------------------------------------

    @app.get(f"{API_PREFIX}/storage", dependencies=auth)
    def storage_info(request: Request) -> dict:
        info = runtime.storage_info(_owner(request))
        if not request.app.state.principal.machine_rights:
            info["can_use_system"] = False
        return info

    @app.put(f"{API_PREFIX}/storage/mode", dependencies=auth)
    def storage_mode(body: StorageMode, request: Request) -> dict:
        client_id = (request.headers.get(CLIENT_ID_HEADER) or "").strip() or None
        return runtime.set_storage_mode(body.kind, body.transfer, _owner(request), client_id)

    @app.post(f"{API_PREFIX}/storage/export", dependencies=auth)
    def storage_export(body: StorageExport, request: Request) -> dict:
        import base64
        import time

        from core.storage.transfer import ARCHIVE_SUFFIX, export_archive

        # Ключ TLS ядра - секрет машины: в архив пользователя службы он не попадает.
        rights = request.app.state.principal.machine_rights
        content = export_archive(runtime.db, sections=body.sections or None, password=body.password,
                                 version=runtime.version, tls_key=runtime.tls_key.export_raw() if rights else "")
        name = time.strftime("dno-tool-data-%Y%m%d-%H%M") + ARCHIVE_SUFFIX
        return {"content_base64": base64.b64encode(content).decode("ascii"), "name": name}

    @app.post(f"{API_PREFIX}/storage/import/preview", dependencies=auth)
    def storage_import_preview(body: StorageImport) -> dict:
        from core.storage.transfer import archive_summary

        return archive_summary(_decode(body.content_base64))

    @app.post(f"{API_PREFIX}/storage/import", dependencies=auth)
    def storage_import(body: StorageImport, request: Request) -> dict:
        from core.storage.transfer import import_archive

        report = import_archive(runtime.db, _decode(body.content_base64), password=body.password,
                                modes=body.modes or None, resolution=body.resolution,
                                tls_key=runtime.tls_key if request.app.state.principal.machine_rights else None)
        runtime.reload_all_data()
        return {"report": report}

    # --- Данные инструментов -----------------------------------------------------

    @app.get(f"{API_PREFIX}/storage/tools", dependencies=auth)
    def tool_namespaces() -> dict:
        return {"namespaces": hub.namespaces()}

    @app.get(f"{API_PREFIX}/storage/inspect", dependencies=auth)
    def storage_inspect() -> dict:
        return hub.inspect()

    @app.get(f"{API_PREFIX}/storage/tools/{{namespace}}", dependencies=auth)
    def tool_items(namespace: str, prefix: str = "") -> dict:
        return {"namespace": namespace, "items": _public(hub.require(namespace).items(prefix))}

    @app.patch(f"{API_PREFIX}/storage/tools/{{namespace}}", dependencies=auth)
    def tool_patch(namespace: str, body: ToolDataPatch) -> dict:
        storage = hub.require(namespace)
        storage.update(body.set, body.delete)
        return {"namespace": namespace, "items": _public(storage.items())}

    @app.delete(f"{API_PREFIX}/storage/tools/{{namespace}}", dependencies=auth)
    def tool_drop(namespace: str) -> dict:
        return {"deleted": hub.require(namespace).drop()}

    @app.get(f"{API_PREFIX}/storage/tools/{{namespace}}/{{key:path}}", dependencies=auth)
    def tool_get(namespace: str, key: str) -> dict:
        storage = hub.require(namespace)
        missing = object()
        value = storage.get(key, missing)
        if value is missing:
            from core.errors import NotFound

            raise NotFound(f"Нет ключа «{key}» в «{namespace}»")
        return {"key": key, "value": public_value(value)}

    @app.put(f"{API_PREFIX}/storage/tools/{{namespace}}/{{key:path}}", dependencies=auth)
    def tool_put(namespace: str, key: str, body: dict) -> dict:
        if "value" not in body:
            raise Invalid("Ожидается {\"value\": ...}")
        storage = hub.require(namespace)
        storage.set(key, body["value"])
        return {"key": key, "value": public_value(storage.get(key))}

    @app.delete(f"{API_PREFIX}/storage/tools/{{namespace}}/{{key:path}}", dependencies=auth)
    def tool_delete(namespace: str, key: str) -> dict:
        return {"deleted": hub.require(namespace).delete(key)}

    # --- Данные инструментов по хостам ----------------------------------------------

    @app.get(f"{API_PREFIX}/storage/host-data/{{namespace}}", dependencies=auth)
    def host_data_all(namespace: str, key: str | None = None) -> dict:
        items = hub.require(namespace).hosts.all(key)
        return {"namespace": namespace, "items": {iid: _public(values) for iid, values in items.items()}}

    @app.get(f"{API_PREFIX}/storage/host-data/{{namespace}}/{{iid}}", dependencies=auth)
    def host_data_items(namespace: str, iid: str, prefix: str = "") -> dict:
        return {"namespace": namespace, "iid": iid, "items": _public(hub.require(namespace).hosts.items(iid, prefix))}

    @app.patch(f"{API_PREFIX}/storage/host-data/{{namespace}}/{{iid}}", dependencies=auth)
    def host_data_patch(namespace: str, iid: str, body: ToolDataPatch) -> dict:
        data = hub.require(namespace).hosts
        data.update(iid, body.set, body.delete)
        return {"namespace": namespace, "iid": iid, "items": _public(data.items(iid))}

    @app.delete(f"{API_PREFIX}/storage/host-data/{{namespace}}/{{iid}}", dependencies=auth)
    def host_data_clear(namespace: str, iid: str) -> dict:
        return {"deleted": hub.require(namespace).hosts.clear(iid)}

    # --- Перенос данных («Помощь > Миграция») -------------------------------------

    @app.post(f"{API_PREFIX}/migration/scan", dependencies=auth)
    def migration_scan(body: MigrationScan, request: Request) -> dict:
        from core.migration import read_source, summary

        source = Path(body.source or str(_default_source(_owner(request)))).expanduser()
        data = read_source(source, runtime.db.box)
        result = summary(data)
        if _is_current_database(runtime, data):
            result["warnings"].append("Источник - текущая база этой копии программы: переносить из неё нечего.")
        return result

    @app.get(f"{API_PREFIX}/migration/defaults", dependencies=auth)
    def migration_defaults(request: Request, home: str = "") -> dict:
        return runtime.migration_defaults(_owner(request), home or None)

    @app.post(f"{API_PREFIX}/migration/run", dependencies=auth)
    def migration_run(body: MigrationRun, request: Request) -> dict:
        from core.migration import apply, read_source

        # Пустой источник - тот же по умолчанию, что у поиска: перенос берёт ровно то, что нашёл поиск.
        data = read_source(Path(body.source or str(_default_source(_owner(request)))).expanduser(), runtime.db.box)
        if data.errors.get("database"):
            raise Invalid(data.errors["database"])
        if _is_current_database(runtime, data):
            raise Invalid("Источник - текущая база этой копии программы: переносить из неё нечего. "
                          "Укажите каталог dno-tool или базу другой копии.")
        if not runtime.tenant and tls_key_stored(data.settings) and body.modes.get("settings", "skip") != "skip":
            # Вместе с настройками переносится ключ TLS ядра: не посреди работы с DNO Recovery.
            runtime.tls_key.guard()
        report = apply(runtime.db, data, dict(body.modes), resolution=body.resolution)
        report.extend(f"{name}: {error}" for name, error in data.errors.items())
        runtime.reload_all_data()
        return {"report": report}


def _public(items: dict[str, Any]) -> dict[str, Any]:
    return {key: public_value(value) for key, value in items.items()}


def _decode(content: str) -> bytes:
    import base64
    import binascii

    try:
        return base64.b64decode(content, validate=True)
    except (binascii.Error, ValueError):
        raise Invalid("Содержимое файла повреждено (base64)") from None


def _is_current_database(runtime: "CoreRuntime", data: Any) -> bool:
    """Источник - файл базы, в которую идёт перенос (перенос базы саму в себя ничего не даёт)."""
    current = runtime.db.path
    return current is not None and data.kind == "database" and Path(data.source).resolve() == Path(current).resolve()


def _default_source(owner: Any = None) -> Path:
    from core import session_user

    return session_user.legacy_data_dir(owner)


__all__: list[Any] = ["register_storage_routes"]
