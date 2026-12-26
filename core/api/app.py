"""Сборка FastAPI-приложения ядра.

Синхронные маршруты (`def`) FastAPI выполняет в пуле потоков: хранилище пишет файлы,
в цикле событий этого делать нельзя. Асинхронный только поток событий.
"""

from __future__ import annotations

import asyncio
import base64
import contextlib
import json
import logging
import os
import time
from pathlib import Path
from typing import TYPE_CHECKING, Any

from fastapi import Depends, FastAPI, Query, Request, WebSocket, WebSocketDisconnect
from fastapi.exceptions import RequestValidationError
from fastapi.responses import JSONResponse
from starlette.exceptions import HTTPException as StarletteHTTPException

from core.api import policy
from core.errors import Conflict, CoreError, Forbidden, Invalid, NotFound, Unauthorized
from core.identity import ADMIN, Principal
from core.storage.machine import REFUSAL
from core.events import CLOSE_EVENT
from core.commands import library
from core.commands.ansible_import import ImportOptions, parse_ansible_yaml
from core.commands.store import parse_commands_text
from core.hosts_import import find_default_files, parse_comp_cab
from core.commands.device import Device
from core.services import ssh_keys
from core.veyon.admin import is_permission_error
from core.text.highlight import LANGUAGES, highlight_lines
from core.security import bearer_token, token_matches
from core import session_user
from core.session_user import SessionUser
from protocol import API_PREFIX, API_VERSION, CAPABILITIES
from protocol.recovery import SCREEN_SOURCE
from protocol.models import (
    CLIENT_ID_HEADER,
    CLIENT_PID_HEADER,
    AnsibleParse,
    CommandsImport,
    CommandsReplace,
    CustomToolbarUpdate,
    CredentialsUpdate,
    JobInput,
    JobStart,
    HostsImport,
    KnownHostsUpdate,
    SshKeyContent,
    SshKeyExport,
    SshKeyGenerate,
    SshKeyImport,
    WS_CLOSE_OVERFLOW,
    EventType,
    FolderCreate,
    FolderRename,
    Health,
    HostCreate,
    HostMove,
    HostPatch,
    HostResult,
    HostsSnapshot,
    RevisionResult,
    StatusCheck,
    HostInfoSubscription,
    StatusSubscription,
    StatusSnapshot,
    SystemInfo,
    TextHighlight,
    ThumbnailSettingsUpdate,
    ThumbnailSubscription,
    FeatureRun,
    ScanStart,
    ScannerSettingsUpdate,
    SftpConflictAnswer,
    SftpList,
    SftpOpen,
    SftpOperation,
    SftpTextLoad,
    SftpTextSave,
    TerminalInput,
    TerminalResize,
    VeyonAdminOperation,
    VeyonDiagnostics,
    VeyonRemoteAccess,
    VeyonSettingsUpdate,
    VncPassword,
    VncScreens,
    VncSettingsUpdate,
    TreeReplace,
)

if TYPE_CHECKING:
    from core.runtime import CoreRuntime

log = logging.getLogger(__name__)

# Код закрытия WebSocket при неверном токене (после accept, чтобы клиент видел код).
WS_CLOSE_UNAUTHORIZED = 4001


def _error(status: int, code: str, message: str, **extra: Any) -> JSONResponse:
    return JSONResponse(
        status_code=status,
        content={"error": {"code": code, "message": message, **extra}},
    )


def create_app(runtime: "CoreRuntime", principal: Principal | None = None) -> FastAPI:
    # Кто обращается: администратор (по умолчанию) или пользователь службы без прав на параметры машины.
    principal = principal or ADMIN

    @contextlib.asynccontextmanager
    async def lifespan(_app: FastAPI):
        runtime.on_started()
        yield

    app = FastAPI(
        title="dno-tool core",
        version=runtime.version,
        lifespan=lifespan,
        docs_url=None,
        redoc_url=None,
        openapi_url=f"{API_PREFIX}/openapi.json",
    )

    @app.exception_handler(CoreError)
    async def core_error(_request: Request, exc: CoreError) -> JSONResponse:
        return _error(exc.status, exc.code, exc.message, **exc.details())

    @app.exception_handler(RequestValidationError)
    async def validation_error(_request: Request, exc: RequestValidationError) -> JSONResponse:
        parts = []
        for item in exc.errors()[:5]:
            where = ".".join(str(p) for p in item.get("loc", ()) if p != "body")
            parts.append(f"{where}: {item.get('msg')}" if where else str(item.get("msg")))
        return _error(422, "invalid", "; ".join(parts) or "Неверный запрос")

    @app.exception_handler(StarletteHTTPException)
    async def http_error(_request: Request, exc: StarletteHTTPException) -> JSONResponse:
        code = {404: "not_found", 405: "invalid", 401: "unauthorized"}.get(
            exc.status_code, "internal"
        )
        return _error(exc.status_code, code, str(exc.detail))

    app.state.principal = principal

    def require_token(request: Request) -> None:
        presented = bearer_token(request.headers.get("authorization"))
        if not token_matches(runtime.token, presented):
            raise Unauthorized("Нужен токен ядра")
        if not principal.machine_rights:
            route = request.scope.get("route")
            if policy.requires_machine_rights(request.method, getattr(route, "path", request.url.path)):
                raise Forbidden(REFUSAL)

    auth = [Depends(require_token)]
    store = runtime.store
    status = runtime.status

    # --- Система ---------------------------------------------------------------

    @app.get(f"{API_PREFIX}/health", response_model=Health)
    def health() -> Health:
        return Health(
            api_version=API_VERSION, version=runtime.version, instance_id=runtime.instance_id,
            mode=runtime.mode, storage=runtime.storage_kind, machine_rights=principal.machine_rights,
        )

    @app.get(f"{API_PREFIX}/system/info", response_model=SystemInfo, dependencies=auth)
    def system_info() -> SystemInfo:
        return SystemInfo(
            version=runtime.version,
            api_version=API_VERSION,
            instance_id=runtime.instance_id,
            pid=os.getpid(),
            data_dir=str(runtime.base),
            started_at=runtime.started_at,
            capabilities=list(CAPABILITIES),
            clients=runtime.hub.client_count(),
            principal=principal.role,
        )

    @app.post(f"{API_PREFIX}/system/shutdown", status_code=202, dependencies=auth)
    def system_shutdown() -> dict:
        if runtime.service_mode:
            raise Forbidden("Ядро работает службой: остановите службу в окне «Настройки > Ядро»")
        # Ответ должен уйти до остановки сервера.
        runtime.request_shutdown(delay=0.1)
        return {"accepted": True}

    # --- Хосты -----------------------------------------------------------------

    @app.get(f"{API_PREFIX}/hosts", response_model=HostsSnapshot, dependencies=auth)
    def hosts_snapshot() -> HostsSnapshot:
        revision, tree = store.snapshot()
        return HostsSnapshot(revision=revision, tree=tree)

    @app.put(f"{API_PREFIX}/hosts/tree", response_model=RevisionResult, dependencies=auth)
    def hosts_replace(body: TreeReplace) -> RevisionResult:
        tree = [node.model_dump() for node in body.tree]
        return RevisionResult(revision=store.replace_tree(tree, body.expected_revision))

    @app.get(f"{API_PREFIX}/hosts/{{iid}}", response_model=HostResult, dependencies=auth)
    def host_get(iid: str) -> HostResult:
        host = store.get(iid)
        return HostResult(revision=store.revision, host=host)

    @app.post(
        f"{API_PREFIX}/hosts", response_model=HostResult, status_code=201, dependencies=auth
    )
    def host_create(body: HostCreate) -> HostResult:
        revision, host = store.create_host(body.folder, body.host, body.expected_revision)
        return HostResult(revision=revision, host=host)

    @app.patch(f"{API_PREFIX}/hosts/{{iid}}", response_model=HostResult, dependencies=auth)
    def host_update(iid: str, body: HostPatch) -> HostResult:
        revision, host = store.update_host(iid, body.fields, body.expected_revision)
        return HostResult(revision=revision, host=host)

    @app.post(
        f"{API_PREFIX}/hosts/{{iid}}/move", response_model=HostResult, dependencies=auth
    )
    def host_move(iid: str, body: HostMove) -> HostResult:
        revision, host = store.move_host(iid, body.folder, body.expected_revision)
        return HostResult(revision=revision, host=host)

    @app.delete(
        f"{API_PREFIX}/hosts/{{iid}}", response_model=RevisionResult, dependencies=auth
    )
    def host_delete(iid: str, expected_revision: int | None = None) -> RevisionResult:
        return RevisionResult(revision=store.delete_host(iid, expected_revision))

    @app.post(
        f"{API_PREFIX}/folders",
        response_model=RevisionResult,
        status_code=201,
        dependencies=auth,
    )
    def folder_create(body: FolderCreate) -> RevisionResult:
        return RevisionResult(revision=store.create_folder(body.path, body.expected_revision))

    @app.patch(f"{API_PREFIX}/folders", response_model=RevisionResult, dependencies=auth)
    def folder_rename(body: FolderRename) -> RevisionResult:
        return RevisionResult(
            revision=store.rename_folder(body.path, body.name, body.expected_revision)
        )

    @app.delete(f"{API_PREFIX}/folders", response_model=RevisionResult, dependencies=auth)
    def folder_delete(
        path: list[str] = Query(..., min_length=1),
        recursive: bool = False,
        expected_revision: int | None = None,
    ) -> RevisionResult:
        return RevisionResult(
            revision=store.delete_folder(path, recursive, expected_revision)
        )

    # --- Статусы ---------------------------------------------------------------

    @app.get(f"{API_PREFIX}/status", response_model=StatusSnapshot, dependencies=auth)
    def status_snapshot() -> StatusSnapshot:
        # Хосты нод - с составным iid, последний статус от их ноды.
        return StatusSnapshot(items=status.snapshot() + runtime.node_clients.status_items())

    @app.post(f"{API_PREFIX}/status/check", dependencies=auth)
    def status_check(body: StatusCheck) -> dict:
        return {"scheduled": status.check_now(body.iids)}

    @app.put(f"{API_PREFIX}/subscriptions/status", dependencies=auth)
    def status_subscribe(body: StatusSubscription, request: Request) -> dict:
        client_id = (request.headers.get(CLIENT_ID_HEADER) or "").strip()
        if not client_id:
            raise Invalid(f"Нужен заголовок {CLIENT_ID_HEADER}")
        if not runtime.has_stream(client_id):
            # Подписка без потока событий не снялась бы никогда.
            raise Conflict("Сначала откройте поток событий", store.revision)
        return {"count": runtime.set_status_subscription(client_id, body.iids)}

    @app.put(f"{API_PREFIX}/subscriptions/host-info", dependencies=auth)
    def host_info_subscribe(body: HostInfoSubscription, request: Request) -> dict:
        client_id = (request.headers.get(CLIENT_ID_HEADER) or "").strip()
        if not client_id:
            raise Invalid(f"Нужен заголовок {CLIENT_ID_HEADER}")
        if not runtime.has_stream(client_id):
            raise Conflict("Сначала откройте поток событий", store.revision)
        runtime.set_host_info_subscription(client_id, body.enabled, body.fields)
        return {"enabled": body.enabled}

    @app.put(f"{API_PREFIX}/subscriptions/thumbnails", dependencies=auth)
    def thumbnail_subscribe(body: ThumbnailSubscription, request: Request) -> dict:
        client_id = (request.headers.get(CLIENT_ID_HEADER) or "").strip()
        if not client_id:
            raise Invalid(f"Нужен заголовок {CLIENT_ID_HEADER}")
        if not runtime.has_stream(client_id):
            raise Conflict("Сначала откройте поток событий", store.revision)
        return {"count": runtime.set_thumbnail_subscription(client_id, body.iids, body.icon_width)}

    # --- Настройки и учётные данные (этап A2) ----------------------------------

    settings_store = runtime.settings_store

    @app.get(f"{API_PREFIX}/settings", dependencies=auth)
    def settings_get() -> dict:
        return settings_store.ui_settings()

    @app.patch(f"{API_PREFIX}/settings", dependencies=auth)
    def settings_patch(body: dict) -> dict:
        return settings_store.patch(body)

    @app.get(f"{API_PREFIX}/custom-toolbar", dependencies=auth)
    def custom_toolbar_get() -> dict:
        return runtime.toolbar.panels()

    @app.put(f"{API_PREFIX}/custom-toolbar", dependencies=auth)
    def custom_toolbar_put(body: CustomToolbarUpdate) -> dict:
        return runtime.toolbar.replace(body.panels)

    @app.get(f"{API_PREFIX}/credentials", dependencies=auth)
    def credentials_get(scope: str = "hosts") -> dict:
        from core.storage.credentials import check_scope

        return runtime.credentials.public(check_scope(scope))

    @app.put(f"{API_PREFIX}/credentials", dependencies=auth)
    def credentials_put(body: CredentialsUpdate, scope: str = "hosts") -> dict:
        from core.storage.credentials import check_scope

        items = None if body.items is None else [item.model_dump() for item in body.items]
        return runtime.credentials.replace(check_scope(scope), items, body.default_iid)

    from core.api.storage_routes import register_storage_routes

    register_storage_routes(app, runtime, auth)

    from core.api.keys_routes import register_key_routes

    register_key_routes(app, runtime, auth)

    from core.api.snapshot_routes import register_snapshot_routes

    register_snapshot_routes(app, runtime, auth, lambda request: client_user(request))
    from core.api.clone_routes import register_clone_routes

    register_clone_routes(app, runtime, auth, lambda request: client_user(request))

    from core.api.partition_routes import register_partition_routes

    register_partition_routes(app, runtime, auth, lambda request: client_user(request))

    from core.api.agent_routes import register_agent_routes

    register_agent_routes(app, runtime, auth)

    from core.api.tls_routes import register_tls_routes

    register_tls_routes(app, runtime, auth)

    from core.api.daemon_routes import register_daemon_routes

    register_daemon_routes(app, runtime, auth)

    # --- Импорт и экспорт списка хостов ----------------------------------------
    # Пути вне /hosts/...: GET /hosts/{iid} объявлен раньше и перехватил бы их.

    @app.get(f"{API_PREFIX}/hosts-file", dependencies=auth)
    def hosts_export() -> dict:
        data = store.export_file_data()
        # text - готовый файл (indent=4, порядок ключей сохранён):
        # клиент записывает его как есть, QJsonDocument отсортировал бы ключи.
        return {"data": data, "text": json.dumps(data, ensure_ascii=False, indent=4)}

    @app.post(f"{API_PREFIX}/hosts-file", dependencies=auth)
    def hosts_import(body: HostsImport) -> dict:
        try:
            raw = json.loads(body.content)
        except ValueError as exc:
            raise Invalid(f"Файл не является JSON: {exc}") from exc
        warnings: list[str] = []
        revision, count = store.import_file_data(raw, body.expected_revision, warnings)
        return {"revision": revision, "count": count, "warnings": warnings}

    @app.get(f"{API_PREFIX}/comp-cab/defaults", dependencies=auth)
    def comp_cab_defaults() -> dict:
        return {"files": find_default_files()}

    @app.post(f"{API_PREFIX}/comp-cab/import", dependencies=auth)
    def hosts_import_comp_cab(body: HostsImport) -> dict:
        parsed = parse_comp_cab(body.content.encode("utf-8"))
        warnings: list[str] = []
        revision, added = store.merge_new_hosts(parsed["tree"], warnings)
        return {"revision": revision, "added": added, "skipped": parsed["skipped"], "count": parsed["count"],
                "warnings": warnings}

    # --- SSH-ключи и known_hosts оператора ---------------------------------------

    @app.get(f"{API_PREFIX}/ssh/keys", dependencies=auth)
    def ssh_keys_list() -> dict:
        core_store = ssh_keys.uses_core_store()
        return {"ssh_dir": str(ssh_keys.ssh_dir()), "keys": ssh_keys.scan_keys(), "core_store": core_store,
                "source": "core_store" if core_store else "files"}

    def _keys_changed() -> None:
        # Набор ключей источника (хранилище ядра или файлы) изменился: окна перечитывают список.
        runtime.hub.publish("core_keys.changed", {})

    @app.post(f"{API_PREFIX}/ssh/keys", dependencies=auth)
    def ssh_keys_generate(body: SshKeyGenerate) -> dict:
        name = ssh_keys.generate_key(body.key_type)
        _keys_changed()
        return {"name": name}

    @app.delete(f"{API_PREFIX}/ssh/keys/{{name}}", dependencies=auth)
    def ssh_keys_delete(name: str) -> dict:
        removed = ssh_keys.delete_key(name)
        _keys_changed()
        return {"removed": removed}

    @app.post(f"{API_PREFIX}/ssh/keys/import", dependencies=auth)
    def ssh_keys_import(body: SshKeyImport) -> dict:
        name = ssh_keys.import_key(body.path, body.name)
        _keys_changed()
        return {"name": name}

    @app.post(f"{API_PREFIX}/ssh/keys/content", dependencies=auth)
    def ssh_keys_content(body: SshKeyContent) -> dict:
        """Ключ по содержимому закрытой части (клиент читает файл пользователя сам)."""
        info = ssh_keys.import_content(body.private, body.name)
        _keys_changed()
        return info

    @app.post(f"{API_PREFIX}/ssh/keys/{{name}}/export", dependencies=auth)
    def ssh_keys_export(name: str, body: SshKeyExport, request: Request) -> dict:
        if body.path is None:
            # Без пути архив отдаётся содержимым: файл сохраняет клиент от имени пользователя.
            filename, data = ssh_keys.export_bytes(name)
            return {"filename": filename, "data": base64.b64encode(data).decode("ascii")}
        with session_user.as_user(client_user(request)):
            return {"path": ssh_keys.export_key(name, body.path)}

    @app.get(f"{API_PREFIX}/ssh/keys/{{name}}/public", dependencies=auth)
    def ssh_keys_public_text(name: str) -> dict:
        return ssh_keys.public_text(name)

    @app.post(f"{API_PREFIX}/ssh/keys/{{name}}/public", dependencies=auth)
    def ssh_keys_public(name: str) -> dict:
        path = ssh_keys.extract_public(name)
        _keys_changed()
        return {"path": path}

    @app.get(f"{API_PREFIX}/ssh/known-hosts", dependencies=auth)
    def known_hosts_get() -> dict:
        return {"path": str(ssh_keys.known_hosts_path()), "entries": ssh_keys.read_known_hosts()}

    @app.put(f"{API_PREFIX}/ssh/known-hosts", dependencies=auth)
    def known_hosts_put(body: KnownHostsUpdate) -> dict:
        ssh_keys.write_known_hosts([e.model_dump() for e in body.entries])
        return {"count": len(body.entries)}

    # --- Задачи и задания (этап B) ---------------------------------------------

    commands = runtime.commands
    jobs = runtime.jobs

    @app.get(f"{API_PREFIX}/commands", dependencies=auth)
    def commands_get() -> dict:
        return commands.snapshot()

    @app.put(f"{API_PREFIX}/commands", dependencies=auth)
    def commands_put(body: CommandsReplace) -> dict:
        return {"revision": commands.replace(body.tasks, body.expected_revision)}

    def _imported(body: CommandsImport) -> Any:
        try:
            return json.loads(body.content)
        except ValueError as exc:
            raise Invalid(str(exc)) from None

    @app.get(f"{API_PREFIX}/commands-file", dependencies=auth)
    def commands_file() -> dict:
        text, count = commands.export_text()
        return {"text": text, "count": count, "message": f"Экспортировано команд: {count}"}

    @app.post(f"{API_PREFIX}/commands/save", dependencies=auth)
    def commands_save() -> dict:
        return {"message": commands.save()}

    @app.post(f"{API_PREFIX}/commands/import-preview", dependencies=auth)
    def commands_import_preview(body: CommandsImport) -> dict:
        imported = _imported(body)
        if body.existing is not None:
            try:
                return library.draft_preview(body.existing, imported)
            except ValueError as exc:
                raise Invalid(str(exc)) from None
        return commands.preview_import(imported)

    @app.post(f"{API_PREFIX}/commands/import", dependencies=auth)
    def commands_import(body: CommandsImport) -> dict:
        if body.existing is not None:
            try:
                return library.draft_import(body.existing, _imported(body), body.mode, body.resolution)
            except ValueError as exc:
                raise Invalid(str(exc)) from None
        if body.mode == "replace":
            try:
                data = parse_commands_text(body.content)
            except ValueError as exc:
                prefix = f"{body.source}: " if body.source else ""
                raise Invalid(f"{prefix}{exc}") from None
            return commands.import_replace(data)
        return commands.import_merge(_imported(body), body.resolution)

    @app.post(f"{API_PREFIX}/commands/download", dependencies=auth)
    def commands_download() -> dict:
        return library.download_commands_json()

    # --- Миниатюры и VNC (этап C) ------------------------------------------------

    def _thumbnail_state(settings: dict) -> dict:
        service = runtime.thumbnails
        backends = {name: bool(service and service.backend_available(name)) for name in ("vnc", "veyon")}
        # Способ связи Veyon решает, какие лимиты действуют на миниатюры Veyon: прямое подключение -
        # лимиты подключений раздела `vnc`, WebAPI и командная строка - лимит WebAPI Veyon.
        transport = runtime.veyon.settings.transport if runtime.veyon is not None else "native"
        hosts = store.hosts()
        # Хостов по источнику (свой источник хоста или источник по умолчанию): окна сравнивают
        # их с числом сеансов источника.
        counts = {"vnc": 0, "veyon": 0}
        default = settings.get("backend")
        for host in hosts:
            backend = host.get("thumbnail_backend") or default
            if backend in counts:
                counts[backend] += 1
        return {"settings": settings, "backends": backends, "hosts": counts,
                "available": bool(service and service.is_available(hosts)), "veyon_transport": transport}

    @app.get(f"{API_PREFIX}/thumbnails/settings", dependencies=auth)
    def thumbnail_settings() -> dict:
        return _thumbnail_state(settings_store.thumbnails())

    @app.put(f"{API_PREFIX}/thumbnails/settings", dependencies=auth)
    def thumbnail_settings_update(body: ThumbnailSettingsUpdate) -> dict:
        return _thumbnail_state(settings_store.set_thumbnails(body.changes))

    @app.get(f"{API_PREFIX}/vnc/settings", dependencies=auth)
    def vnc_settings() -> dict:
        return settings_store.vnc()

    @app.put(f"{API_PREFIX}/vnc/settings", dependencies=auth)
    def vnc_settings_update(body: VncSettingsUpdate) -> dict:
        return settings_store.set_vnc(body.vnc_port, body.vnc_password, body.vnc_password_login)

    vnc_host = runtime.vnc_host
    veyon = runtime.veyon

    @app.get(f"{API_PREFIX}/veyon/status", dependencies=auth)
    def veyon_status(refresh: bool = False) -> dict:
        return veyon.status(refresh)

    admin = runtime.veyon_admin

    # --- Сканер хостов (этап F) ----------------------------------------------------

    @app.get(f"{API_PREFIX}/scanner/settings", dependencies=auth)
    def scanner_settings() -> dict:
        from core.scanner.netinfo import default_subnet
        from core.scanner.scanner_icmp import check_icmplib

        availability = check_icmplib()
        return {**settings_store.scanner_settings(), "default_subnet": default_subnet(),
                "icmplib": {"available": availability.available, "reason": availability.reason}}

    @app.put(f"{API_PREFIX}/scanner/settings", dependencies=auth)
    def scanner_settings_update(body: ScannerSettingsUpdate) -> dict:
        return settings_store.set_scanner(body.model_dump())

    # --- Веб-сервер управления (этап H) -----------------------------------------------------

    def _web_document() -> dict:
        from core.web.config import load_web_config, masked_settings
        from core.web.tls import default_names

        # Веб принадлежит системному runtime: пользователь службы видит его настройки (без секретов).
        cfg = load_web_config(runtime.machine.settings_store)
        return {"settings": masked_settings(cfg), "status": runtime.web.status(), "default_names": default_names()}

    @app.get(f"{API_PREFIX}/web", dependencies=auth)
    def web_get() -> dict:
        return _web_document()

    @app.put(f"{API_PREFIX}/web/settings", dependencies=auth)
    def web_settings_update(body: dict) -> dict:
        """Сохранить настройки окна (пароль-маска - прежний); порт нод занимать нельзя."""
        from core.web.config import load_web_config, merge_settings, save_web_config

        document = runtime.settings_store.document()
        merged = merge_settings(load_web_config(runtime.settings_store), body)
        nodes = document.get("nodes") if isinstance(document.get("nodes"), dict) else {}
        listen_port = nodes.get("listen_port", 8801)
        if nodes.get("listen_enabled") and merged.port == listen_port:
            raise Invalid(f"Порт {merged.port} занят приёмом подключений нод (Настройки > Ноды). Выберите другой порт.")
        agents = runtime.agents.config()
        if merged.enabled and agents.listen_enabled and merged.port == agents.listen_port:
            raise Invalid(f"Порт {merged.port} занят сервером агентов хостов. Выберите другой порт.")
        save_web_config(runtime.settings_store, merged)
        sessions = getattr(runtime, "web_sessions", None)
        if sessions is not None:
            sessions.revoke_invalid()
        return _web_document()

    @app.post(f"{API_PREFIX}/web/viewer-link", dependencies=auth)
    def web_viewer_link(body: dict) -> dict:
        """Одноразовая ссылка на экран хоста в браузере (vnc.html с сервером KRFB) от имени
        первого локального пользователя веб-доступа."""
        from urllib.parse import urlencode

        from core.web.auth import local_operator
        from core.web.config import load_web_config

        iid = body.get("iid") if isinstance(body, dict) else None
        if not isinstance(iid, str) or not iid:
            raise Invalid("Нужен iid хоста")
        host = runtime.store.get(iid)
        operator = local_operator(load_web_config(runtime.settings_store))
        if operator is None:
            raise Invalid("Веб-доступ не настроен (пользователи веб-сервера не заданы) - браузерный вьювер krfb "
                          "недоступен. Настройте веб-доступ (Настройки - Удалённое управление - "
                          "Веб-сервер управления).")
        status = runtime.web.status()
        sessions = getattr(runtime, "web_sessions", None)
        if not status["running"] or sessions is None:
            raise Invalid("Веб-сервер управления не запущен. Запустите его: Настройки - Удалённое управление - "
                          "Веб-сервер управления.")
        query = urlencode({"iid": iid, "backend": "krfb", "view": 1 if body.get("view") else 0,
                           "name": str(host.get("host") or "")})
        token = sessions.issue_ticket(*operator, f"/vnc.html?{query}")
        return {"url": f"{status['url']}/api/session/ticket/{token}"}

    @app.post(f"{API_PREFIX}/web/{{action}}", dependencies=auth)
    def web_control(action: str) -> dict:
        """start, stop или restart; запуск ждёт до 30 с (выполняется в пуле API)."""
        if action not in ("start", "stop", "restart"):
            raise NotFound("Неизвестное действие")
        if action == "stop":
            runtime.web.stop()
            ok = True
        else:
            ok = runtime.web.start() if action == "start" else runtime.web.restart()
        return {"ok": ok, "status": runtime.web.status()}

    # --- Ноды (этап H) -------------------------------------------------------------------

    def _node_view(record: Any) -> dict:
        from core.nodes.crypto import fingerprint_from_pubkey

        return {"iid": record.iid, "name": record.name, "host": record.host, "port": record.port,
                "fingerprint": fingerprint_from_pubkey(record.pubkey), "autoconnect": record.autoconnect,
                "has_secret": bool(record.secret), "diagnostics": runtime.nodes.get_diagnostics(record.iid)}

    def _nodes_document() -> dict:
        from core.nodes.ban import is_banned

        nodes = runtime.nodes
        config = nodes.config()
        return {
            "settings": {"listen_enabled": config.listen_enabled, "listen_port": config.listen_port,
                         "show_in_tree": config.show_in_tree, "poll_interval_sec": config.poll_interval_sec},
            "server": runtime.node_server.status(),
            "fingerprint": nodes.get_fingerprint(),
            "master": {"supported": nodes.master_key_supported(), "loaded": nodes.has_master_key()},
            "banned": is_banned(),
            "load_error": config.load_error,
            "nodes": [_node_view(record) for record in config.nodes],
        }

    @app.get(f"{API_PREFIX}/nodes", dependencies=auth)
    def nodes_get() -> dict:
        return _nodes_document()

    @app.put(f"{API_PREFIX}/nodes/settings", dependencies=auth)
    def nodes_settings(body: dict) -> dict:
        """Приём подключений и порт сервера ноды, показ секций нод в дереве.

        Смена приёма или порта перезапускает сервер ноды (выключение - останавливает);
        restart: true - перезапуск и без изменений («Применить настройки сервера»)."""
        nodes = runtime.nodes
        config = nodes.config()
        enabled = body.get("listen_enabled", config.listen_enabled)
        port = body.get("listen_port", config.listen_port)
        if not isinstance(enabled, bool) or type(port) is not int or not 1 <= port <= 65535:
            raise Invalid("Порт должен быть целым числом от 1 до 65535")
        from core.web.config import load_web_config

        web_port = load_web_config(runtime.settings_store).port
        if enabled and port == web_port:
            raise Invalid(f"Порт {web_port} указан в настройках веб-сервера управления. Выберите другой порт.")
        agents = runtime.agents.config()
        if enabled and agents.listen_enabled and port == agents.listen_port:
            raise Invalid(f"Порт {port} занят сервером агентов хостов. Выберите другой порт.")
        if "show_in_tree" in body:
            if not isinstance(body["show_in_tree"], bool):
                raise Invalid("show_in_tree - логическое значение")
            nodes.set_show_in_tree(body["show_in_tree"])
        if (enabled, port) != (config.listen_enabled, config.listen_port) or body.get("restart") is True:
            nodes.set_listen_settings(port, enabled)
            runtime.node_server.stop()
            if enabled:
                runtime.node_server.start()
        return _nodes_document()

    @app.post(f"{API_PREFIX}/nodes/server/{{action}}", dependencies=auth)
    def nodes_server(action: str) -> dict:
        if action not in ("start", "stop", "restart"):
            raise NotFound("Неизвестное действие")
        if action == "stop":
            runtime.node_server.stop()
            ok = True
        else:
            ok = runtime.node_server.start() if action == "start" else runtime.node_server.restart()
        return {"ok": ok, "server": runtime.node_server.status()}

    @app.get(f"{API_PREFIX}/nodes/access-key", dependencies=auth)
    def nodes_access_key() -> dict:
        """Ключ доступа этой ноды (передаётся операторам других нод)."""
        return {"access_key": runtime.nodes.get_access_key(), "fingerprint": runtime.nodes.get_fingerprint()}

    @app.post(f"{API_PREFIX}/nodes/access-key/regenerate", dependencies=auth)
    def nodes_access_key_regenerate() -> dict:
        runtime.nodes.regenerate_access_key()
        return nodes_access_key()

    @app.post(f"{API_PREFIX}/nodes/master-key", dependencies=auth)
    def nodes_master_key(body: dict) -> dict:
        ok, message = runtime.nodes.import_master_key(str(body.get("text") or "") if isinstance(body, dict) else "")
        return {"ok": ok, "message": message}

    @app.delete(f"{API_PREFIX}/nodes/master-key", dependencies=auth)
    def nodes_master_key_remove() -> dict:
        runtime.nodes.remove_master_key()
        return {"ok": True}

    @app.post(f"{API_PREFIX}/nodes/ban/lift", dependencies=auth)
    def nodes_ban_lift(body: dict | None = None) -> dict:
        ok, message = runtime.nodes.lift_ban(str((body or {}).get("text") or ""))
        return {"ok": ok, "message": message}

    @app.post(f"{API_PREFIX}/nodes/probe-master", dependencies=auth)
    def nodes_probe_master(body: dict) -> dict:
        port = body.get("port") if isinstance(body, dict) else None
        if type(port) is not int:
            raise Invalid("Порт должен быть целым числом от 1 до 65535")
        ok, message, pubkey = runtime.nodes.probe_master_node(str(body.get("host") or ""), port)
        return {"ok": ok, "message": message, "pubkey": pubkey}

    @app.post(f"{API_PREFIX}/nodes", dependencies=auth)
    def nodes_add(body: dict) -> dict:
        port = body.get("port", 8801)
        ok, message, record = runtime.nodes.add_node(str(body.get("name") or ""), str(body.get("host") or ""),
                                                     port, str(body.get("access_key") or ""),
                                                     pubkey=str(body.get("pubkey") or ""))
        return {"ok": ok, "message": message, "node": _node_view(record) if record else None}

    @app.put(f"{API_PREFIX}/nodes/visibility", dependencies=auth)
    def nodes_visibility(body: dict, request: Request) -> dict:
        """Ноды показаны в окне (переключатель «Ноды» дерева): пока ни у одного окна - подключений нет."""
        client_id = (request.headers.get(CLIENT_ID_HEADER) or "").strip()
        if not client_id:
            raise Invalid(f"Нужен заголовок {CLIENT_ID_HEADER}")
        if not runtime.has_stream(client_id):
            raise Conflict("Сначала откройте поток событий", store.revision)
        visible = body.get("visible") if isinstance(body, dict) else None
        if not isinstance(visible, bool):
            raise Invalid("visible - логическое значение")
        runtime.node_clients.set_visible(client_id, visible)
        return {"visible": visible}

    @app.put(f"{API_PREFIX}/nodes/{{iid}}", dependencies=auth)
    def nodes_update(iid: str, body: dict) -> dict:
        def text(key: str) -> str | None:
            value = body.get(key)
            return value if isinstance(value, str) else None

        autoconnect = body.get("autoconnect")
        ok, message = runtime.nodes.update_node(iid, text("name"), text("host"), body.get("port"),
                                                text("access_key"),
                                                autoconnect if isinstance(autoconnect, bool) else None)
        if not ok and message == "Нода не найдена":
            raise NotFound(message)
        return {"ok": ok, "message": message}

    @app.delete(f"{API_PREFIX}/nodes/{{iid}}", dependencies=auth)
    def nodes_delete(iid: str) -> dict:
        ok, message = runtime.nodes.delete_node(iid)
        if not ok:
            raise NotFound(message)
        return {"ok": ok, "message": message}

    @app.get(f"{API_PREFIX}/nodes/hosts", dependencies=auth)
    def nodes_hosts() -> dict:
        """Подключённые ноды: доступность и дерево хостов (хост ноды в API - «<iid хоста>@<iid ноды>»).

        title - подпись секции в дереве окна: имя записи ноды, иначе её адрес.
        """
        views = runtime.node_clients.views()
        for view in views:
            record = runtime.nodes.node(view["iid"])
            view["title"] = (record.name or record.host) if record is not None else view.get("name", "")
        return {"nodes": views}

    @app.post(f"{API_PREFIX}/nodes/{{iid}}/hosts", dependencies=auth)
    def nodes_host_change(iid: str, body: dict) -> dict:
        """Изменить или удалить хост на ноде: {"op": "update", "iid", "device"} или {"op": "delete", "iid"}."""
        client = runtime.node_clients.client(iid)
        if client is None:
            raise NotFound("Нода не подключена")
        if not isinstance(body, dict) or body.get("op") not in ("update", "delete"):
            raise Invalid("Операция: update или delete")
        try:
            response = client.request("POST", "/api/node/hosts", body)
        except Exception as error:  # noqa: BLE001 - нода недоступна
            return {"ok": False, "message": f"Нода недоступна: {error}"}
        if response.status_code != 200:
            detail = response.json().get("detail") if response.headers.get(
                "content-type", "").startswith("application/json") else ""
            return {"ok": False, "message": str(detail or f"HTTP {response.status_code}")}
        return response.json()

    @app.post(f"{API_PREFIX}/hosts/{{ref}}/node-viewer", dependencies=auth)
    def node_host_viewer(ref: str, body: dict | None = None) -> dict:
        """Адрес страницы экрана хоста ноды на её веб-сервере (браузер оператора, кадры не через ядро)."""
        from urllib.parse import quote

        client, host_iid, host = runtime.node_clients.resolve(ref)
        if client is None or host is None:
            raise NotFound("Хост ноды не найден или нода не подключена")
        view = 1 if (body or {}).get("view") else 0
        try:
            response = client.request("GET", f"/api/node/vnc/{quote(host_iid, safe='')}?view={view}", timeout=15)
        except Exception as error:  # noqa: BLE001
            return {"ok": False, "error": f"Нода недоступна: {error}"}
        if response.status_code != 200:
            return {"ok": False, "error": f"HTTP {response.status_code}"}
        return response.json()

    @app.post(f"{API_PREFIX}/nodes/{{iid}}/check", dependencies=auth)
    def nodes_check(iid: str) -> dict:
        """Проверка подключения: рукопожатие без сохранения токена."""
        if runtime.nodes.node(iid) is None:
            raise NotFound("Нода не найдена")
        ok, message, info = runtime.nodes.handshake(iid)
        if info:
            info = {key: value for key, value in info.items() if key != "token"}
        return {"ok": ok, "message": message, "info": info, "diagnostics": runtime.nodes.get_diagnostics(iid)}

    @app.post(f"{API_PREFIX}/nodes/{{iid}}/{{action}}", dependencies=auth)
    def nodes_remote(iid: str, action: str) -> dict:
        """block, unblock (только с мастер-ключом), wipe - служебные команды удалённой ноде."""
        handlers = {"block": runtime.nodes.block_remote_node, "unblock": runtime.nodes.unblock_remote_node,
                    "wipe": runtime.nodes.wipe_remote_node}
        if action not in handlers:
            raise NotFound("Неизвестное действие")
        if runtime.nodes.node(iid) is None:
            raise NotFound("Нода не найдена")
        ok, message = handlers[action](iid)
        return {"ok": ok, "message": message}

    @app.post(f"{API_PREFIX}/web/tls/generate", dependencies=auth)
    def web_tls_generate(body: dict) -> dict:
        from core.web.tls import WebTlsError, generate_certificate, parse_names

        names = body.get("names", "")
        try:
            generate_certificate(parse_names(names if isinstance(names, str) else " ".join(map(str, names))))
        except WebTlsError as error:
            raise Invalid(str(error)) from None
        return web_tls_inspect({"mode": "generated"})

    @app.post(f"{API_PREFIX}/web/tls/inspect", dependencies=auth)
    def web_tls_inspect(body: dict) -> dict:
        """Сведения о сертификате режима окна: срок, имена, отпечаток, путь для сохранения."""
        from core.web.tls import GENERATED_CERT_NAME, GENERATED_KEY_NAME, WebTlsError, generated_directory, inspect_certificate

        mode = body.get("mode")
        if mode == "generated":
            cert = generated_directory() / GENERATED_CERT_NAME
            key = generated_directory() / GENERATED_KEY_NAME
            if not cert.is_file():
                return {"ok": False, "message": "Сертификат ещё не выпущен.", "cert_path": ""}
        elif mode == "custom":
            cert, key = Path(str(body.get("cert_path") or "").strip()), Path(str(body.get("key_path") or "").strip())
            if not str(body.get("cert_path") or "").strip() or not str(body.get("key_path") or "").strip():
                return {"ok": False, "message": "Укажите файлы сертификата и ключа.", "cert_path": ""}
        else:
            return {"ok": False, "message": "", "cert_path": ""}
        try:
            info = inspect_certificate(cert, key)
        except WebTlsError as error:
            return {"ok": False, "message": f"Ошибка: {error}", "cert_path": ""}
        return {"ok": True, "expired": info.expired, "not_after": info.not_after.timestamp(), "names": list(info.names),
                "fingerprint": info.fingerprint_sha256, "cert_path": str(cert), "message": ""}

    @app.post(f"{API_PREFIX}/web/ldap/check", dependencies=auth)
    def web_ldap_check(body: dict) -> dict:
        """Проверить вход с настройками LDAP из окна, без сохранения (маска пароля - сохранённый)."""
        from core.web.config import PASSWORD_MASK, load_web_config
        from core.web.ldap_auth import check_ldap_login
        from core.web.ldap_config import normalize_ldap_config

        ldap = dict(body.get("ldap") or {})
        if ldap.get("bind_password") == PASSWORD_MASK:
            ldap["bind_password"] = load_web_config(runtime.settings_store).ldap.bind_password
        ldap["enabled"] = True
        try:
            cfg = normalize_ldap_config(ldap, strict=True)
        except ValueError as error:
            return {"ok": False, "message": str(error)}
        ok, message = check_ldap_login(cfg, str(body.get("username") or "").strip(), str(body.get("password") or ""))
        return {"ok": ok, "message": message}

    # --- Мониторинг ресурсов (этап H) -------------------------------------------------------

    @app.get(f"{API_PREFIX}/monitor", dependencies=auth)
    def monitor_snapshot() -> dict:
        """Пулы и задачи ядра, метрики миниатюр, процесс Veyon (сведения процесса - раз в 5 с)."""
        return runtime.monitor.snapshot()

    @app.post(f"{API_PREFIX}/monitor/veyon-restart", dependencies=auth)
    def monitor_veyon_restart() -> dict:
        """Перезапуск локальной службы Veyon (сброс памяти WebAPI); запрос прав - на машине ядра."""
        outcome = runtime.veyon_admin.restart_service()
        runtime.veyon.invalidate_installed_cache()
        runtime.monitor.invalidate_veyon()
        return {"ok": outcome.ok, "error": "" if outcome.ok else outcome.error}

    # --- Карта сети (этап F) --------------------------------------------------------------

    def _topology_client(request: Request) -> str:
        client_id = (request.headers.get(CLIENT_ID_HEADER) or "").strip()
        if not client_id:
            raise Invalid(f"Нужен заголовок {CLIENT_ID_HEADER}")
        if not runtime.has_stream(client_id):
            raise Conflict("Сначала откройте поток событий", store.revision)
        return client_id

    @app.get(f"{API_PREFIX}/topology/settings", dependencies=auth)
    def topology_settings_get() -> dict:
        return runtime.settings_store.topology_settings()

    @app.put(f"{API_PREFIX}/topology/settings", dependencies=auth)
    def topology_settings_update(body: dict) -> dict:
        return runtime.settings_store.set_topology(body)

    @app.post(f"{API_PREFIX}/topology/scans", status_code=202, dependencies=auth)
    def topology_scan_start(body: dict, request: Request) -> dict:
        """Скан подсетей: пинг-развёртка, трассировки, имена, типы; итог - события topology.batch."""
        return runtime.topology.start(_topology_client(request), body)

    @app.post(f"{API_PREFIX}/topology/scans/{{scan_id}}/cancel", dependencies=auth)
    def topology_scan_cancel(scan_id: str) -> dict:
        return {"cancelled": runtime.topology.cancel(scan_id)}

    @app.post(f"{API_PREFIX}/topology/traces", status_code=202, dependencies=auth)
    def topology_trace_start(body: dict, request: Request) -> dict:
        """Персональная трассировка одного хоста; итог - событие topology.trace."""
        return runtime.topology.trace(_topology_client(request), body)

    @app.post(f"{API_PREFIX}/topology/traces/{{trace_id}}/cancel", dependencies=auth)
    def topology_trace_cancel(trace_id: str) -> dict:
        return {"cancelled": runtime.topology.cancel_trace(trace_id)}

    # --- Медиадвижок PyAV / FFmpeg (этап G) ------------------------------------------------

    @app.post(f"{API_PREFIX}/media/diagnostics", status_code=202, dependencies=auth)
    def media_diagnostics_start(body: dict, request: Request) -> dict:
        """Проверка комплекта (и пробное кодирование CPU / GPU); итог - события media.*."""
        client_id = (request.headers.get(CLIENT_ID_HEADER) or "").strip()
        if not client_id:
            raise Invalid(f"Нужен заголовок {CLIENT_ID_HEADER}")
        return {"run_id": runtime.media_diagnostics.start(client_id, bool(body.get("check_gpu")))}

    @app.post(f"{API_PREFIX}/media/diagnostics/{{run_id}}/cancel", dependencies=auth)
    def media_diagnostics_cancel(run_id: str) -> dict:
        return {"cancelled": runtime.media_diagnostics.cancel(run_id)}

    # --- Камеры ЕЦХД (этап G) --------------------------------------------------------------

    def _camera_tree_dict(tree: Any) -> dict:
        """Дерево камер из упорядоченного списка [[адрес, [[кабинет, [[камера, адрес RTSP]]]]]]."""
        def pairs(value: Any) -> list:
            if not isinstance(value, list) or not all(isinstance(i, list) and len(i) == 2 for i in value):
                raise Invalid("camera_tree - список пар [имя, значение]")
            return value

        result: dict = {}
        for address, cabinets in pairs(tree):
            result[address] = {}
            for cabinet, cams in pairs(cabinets):
                result[address][cabinet] = {name: ip for name, ip in pairs(cams)}
        return result

    def _camera_settings() -> dict:
        """Параметры камер, дерево и ссылки камер на учётные данные (сами учётные данные -
        GET /credentials?scope=cameras)."""
        from dataclasses import asdict

        cfg, error = runtime.camera_store.load()
        data = asdict(cfg)
        # Порядок адресов, кабинетов и камер: клиент Qt разбирает JSON-объекты без порядка ключей.
        data["camera_tree"] = [[address, [[cabinet, [[name, ip] for name, ip in cams.items()]]
                                          for cabinet, cams in cabinets.items()]]
                               for address, cabinets in data["cameras"].items()]
        return {"settings": data, "load_error": error}

    @app.get(f"{API_PREFIX}/cameras", dependencies=auth)
    def cameras_get() -> dict:
        return {**_camera_settings(), "state": runtime.cameras.state()}

    @app.put(f"{API_PREFIX}/cameras/settings", dependencies=auth)
    def cameras_settings_update(body: dict) -> dict:
        settings = body.get("settings")
        if settings is not None and not isinstance(settings, dict):
            raise Invalid("settings - объект")
        data = dict(settings or {})
        tree = data.pop("camera_tree", None)
        if tree is not None:
            data["cameras"] = _camera_tree_dict(tree)
        runtime.camera_store.save(data)
        return _camera_settings()

    @app.post(f"{API_PREFIX}/cameras/{{iid}}/start", dependencies=auth)
    def cameras_start(iid: str, request: Request) -> dict:
        runtime.cameras.start(iid, client_user(request))
        return runtime.cameras.state()

    @app.post(f"{API_PREFIX}/cameras/{{iid}}/stop", dependencies=auth)
    def cameras_stop(iid: str) -> dict:
        runtime.cameras.stop(iid)
        return runtime.cameras.state()

    @app.post(f"{API_PREFIX}/cameras/stop_all", dependencies=auth)
    def cameras_stop_all() -> dict:
        runtime.cameras.stop_all()
        return runtime.cameras.state()

    @app.get(f"{API_PREFIX}/cameras/{{iid}}/stream", dependencies=auth)
    def cameras_stream(iid: str) -> dict:
        """Адрес потока с учётными данными для просмотра и внешнего плеера (только клиенту ядра)."""
        camera = runtime.cameras.camera(iid)
        try:
            url = camera.rtsp_url
        except ValueError as error:
            raise Invalid(str(error)) from None
        return {"url": url, "caption": camera.caption}

    @app.get(f"{API_PREFIX}/cameras/{{iid}}/record_dir", dependencies=auth)
    def cameras_record_dir(iid: str) -> dict:
        return {"path": runtime.cameras.record_dir(iid)}

    @app.post(f"{API_PREFIX}/cameras/recordings", dependencies=auth)
    def cameras_recordings(body: dict) -> dict:
        iids = body.get("iids")
        if not isinstance(iids, list):
            raise Invalid("iids - список")
        return {"recordings": runtime.cameras.completed_recordings([str(i) for i in iids])}

    @app.post(f"{API_PREFIX}/cameras/probe", status_code=202, dependencies=auth)
    def cameras_probe(body: dict, request: Request) -> dict:
        """Проверка несохранённых полей камеры: учётные данные credential_iid, иначе default_iid
        (нет поля - сохранённые по умолчанию)."""
        from core.cameras.model import CameraModel

        client_id = (request.headers.get(CLIENT_ID_HEADER) or "").strip()
        if not client_id:
            raise Invalid(f"Нужен заголовок {CLIENT_ID_HEADER}")
        default_iid = body.get("default_iid")
        login, password, error = runtime.camera_store.resolve(
            str(body.get("credential_iid") or ""), None if default_iid is None else str(default_iid))
        camera = CameraModel("", "", str(body.get("name") or ""), str(body.get("ip_address") or "").strip(), login,
                             password, credential_error=error)
        try:
            _ = camera.rtsp_url
        except ValueError as exc:
            raise Invalid(str(exc)) from None
        timeout = body.get("timeout", 10)
        timeout = timeout if type(timeout) is int and 1 <= timeout <= 120 else 10
        return {"probe_id": runtime.cameras.probe(client_id, camera, timeout)}

    @app.post(f"{API_PREFIX}/cameras/preview_path", dependencies=auth)
    def cameras_preview_path(body: dict) -> dict:
        """Пример пути записи по несохранённым шаблонам окна настроек."""
        import datetime

        from core.cameras.model import CameraModel

        now = datetime.datetime.now()
        camera = CameraModel(address="Адрес", cabinet="Кабинет", camera_name="Камера", ip_address="0.0.0.0",
                             output_path=str(body.get("output") or "").strip(),
                             path_mask=str(body.get("path_mask") or "").strip(),
                             file_mask=str(body.get("file_mask") or "").strip())
        try:
            return {"path": str(camera.record_dir(now) / f"{camera.file_stem(now)}_….mkv"), "error": False}
        except Exception:  # noqa: BLE001 - любой отказ шаблона показывается одной строкой
            return {"path": "<ошибка шаблона>", "error": True}

    @app.get(f"{API_PREFIX}/cameras/hardware", dependencies=auth)
    def cameras_hardware() -> dict:
        """Названия видеокарты и процессора для подписей способа декодирования."""
        from core.cameras.hardware import camera_hardware_names

        try:
            gpu, cpu = camera_hardware_names()
        except OSError:
            gpu, cpu = "GPU", "CPU"
        return {"gpu": gpu, "cpu": cpu}

    @app.post(f"{API_PREFIX}/cameras/discover", status_code=202, dependencies=auth)
    def cameras_discover(body: dict, request: Request) -> dict:
        """Поиск путей RTSP по известным камерам для несохранённых строк окна: учётные данные
        credential_iid строки, иначе default_iid (нет поля - сохранённые по умолчанию)."""
        import re
        from uuid import uuid4

        client_id = (request.headers.get(CLIENT_ID_HEADER) or "").strip()
        if not client_id:
            raise Invalid(f"Нужен заголовок {CLIENT_ID_HEADER}")
        items = body.get("cameras")
        if not isinstance(items, list) or not items or len(items) > 1024:
            raise Invalid("cameras - непустой список, не больше 1024 камер")
        default_iid = body.get("default_iid")
        resolve = runtime.camera_store.resolver(None if default_iid is None else str(default_iid))
        cameras = []
        for item in items:
            if not isinstance(item, dict):
                raise Invalid("Камера - объект {iid, ip_address, credential_iid}")
            login, password, error = resolve(str(item.get("credential_iid") or ""))
            cameras.append({"iid": str(item.get("iid") or ""), "address": str(item.get("ip_address") or "").strip(),
                            "login": login, "password": password, "credential_error": error})
        # Номер поиска задаёт окно: события первых камер приходят раньше ответа.
        discover_id = str(body.get("discover_id") or "")
        if re.fullmatch(r"[0-9a-f]{32}", discover_id) is None:
            discover_id = uuid4().hex
        timeout = body.get("timeout", 5)
        timeout = timeout if type(timeout) is int and 1 <= timeout <= 30 else 5
        return {"discover_id": runtime.cameras.discover(client_id, discover_id, cameras, timeout)}

    @app.post(f"{API_PREFIX}/cameras/discover/{{discover_id}}/cancel", dependencies=auth)
    def cameras_discover_cancel(discover_id: str) -> dict:
        return {"cancelled": runtime.cameras.cancel_probe(discover_id)}

    @app.post(f"{API_PREFIX}/cameras/probe/{{probe_id}}/cancel", dependencies=auth)
    def cameras_probe_cancel(probe_id: str) -> dict:
        return {"cancelled": runtime.cameras.cancel_probe(probe_id)}

    # --- Диагностика (этап F) --------------------------------------------------------------

    @app.post(f"{API_PREFIX}/diagnostics/runs", status_code=202, dependencies=auth)
    def diagnostics_start(request: Request, body: dict) -> dict:
        client_id = (request.headers.get(CLIENT_ID_HEADER) or "").strip()
        if not client_id:
            raise Invalid(f"Нужен заголовок {CLIENT_ID_HEADER}")
        if not runtime.has_stream(client_id):
            raise Conflict("Сначала откройте поток событий", store.revision)
        iids = body.get("iids")
        components = body.get("components")
        if not isinstance(iids, list) or not isinstance(components, list):
            raise Invalid("iids и components - списки")
        return runtime.diagnostics.start(client_id, [str(i) for i in iids], [str(c) for c in components],
                                         str(body.get("run_id") or ""))

    @app.post(f"{API_PREFIX}/diagnostics/runs/{{run_id}}/cancel", dependencies=auth)
    def diagnostics_cancel(run_id: str, request: Request) -> dict:
        client_id = (request.headers.get(CLIENT_ID_HEADER) or "").strip() or None
        return {"cancelled": runtime.diagnostics.cancel(run_id, client_id)}

    # --- Пингер (этап F) -------------------------------------------------------------------

    @app.get(f"{API_PREFIX}/pinger/settings", dependencies=auth)
    def pinger_settings() -> dict:
        return settings_store.pinger_settings()

    @app.put(f"{API_PREFIX}/pinger/settings", dependencies=auth)
    def pinger_settings_update(body: dict) -> dict:
        return settings_store.set_pinger(body)

    @app.post(f"{API_PREFIX}/pinger/sessions", status_code=202, dependencies=auth)
    def pinger_open(request: Request) -> dict:
        client_id = (request.headers.get(CLIENT_ID_HEADER) or "").strip()
        if not client_id:
            raise Invalid(f"Нужен заголовок {CLIENT_ID_HEADER}")
        if not runtime.has_stream(client_id):
            raise Conflict("Сначала откройте поток событий", store.revision)
        return runtime.pinger.open(client_id)

    @app.delete(f"{API_PREFIX}/pinger/sessions/{{session_id}}", dependencies=auth)
    def pinger_close(session_id: str, request: Request) -> dict:
        client_id = (request.headers.get(CLIENT_ID_HEADER) or "").strip() or None
        return {"closed": runtime.pinger.close(session_id, client_id)}

    @app.post(f"{API_PREFIX}/pinger/sessions/{{session_id}}/start", dependencies=auth)
    def pinger_start(session_id: str, request: Request, body: dict) -> dict:
        client_id = (request.headers.get(CLIENT_ID_HEADER) or "").strip() or None
        return runtime.pinger.start(session_id, client_id, str(body.get("host") or ""), str(body.get("worker") or ""))

    @app.post(f"{API_PREFIX}/pinger/sessions/{{session_id}}/stop", dependencies=auth)
    def pinger_stop(session_id: str, request: Request, body: dict) -> dict:
        client_id = (request.headers.get(CLIENT_ID_HEADER) or "").strip() or None
        return runtime.pinger.stop(session_id, client_id, str(body.get("host") or ""))

    @app.get(f"{API_PREFIX}/scanner/range", dependencies=auth)
    def scanner_range(text: str = "") -> dict:
        """Проверка диапазона для подсказки окна: первый и последний адрес, число адресов."""
        from core.scanner.scanner_range import ScannerAddressRange

        try:
            addresses = ScannerAddressRange(text)
        except ValueError as error:
            raise Invalid(str(error)) from None
        return {"first": addresses[0], "last": addresses[-1], "count": len(addresses)}

    @app.post(f"{API_PREFIX}/scanner/scans", status_code=202, dependencies=auth)
    def scanner_start(body: ScanStart, request: Request) -> dict:
        client_id = (request.headers.get(CLIENT_ID_HEADER) or "").strip()
        if not client_id:
            raise Invalid(f"Нужен заголовок {CLIENT_ID_HEADER}")
        if not runtime.has_stream(client_id):
            raise Conflict("Сначала откройте поток событий", store.revision)
        stream_login = None
        if body.streams:
            login, password, error = runtime.camera_store.resolver("")(body.stream_credential_iid)
            if error:
                raise Invalid(error)
            stream_login = (login, password)
        return runtime.scanner.start(client_id, body.model_dump(), stream_login)

    @app.post(f"{API_PREFIX}/scanner/scans/{{scan_id}}/cancel", dependencies=auth)
    def scanner_cancel(scan_id: str) -> dict:
        return {"cancelled": runtime.scanner.cancel(scan_id)}

    @app.get(f"{API_PREFIX}/scanner/scans/current", dependencies=auth)
    def scanner_current() -> dict:
        return {"scan": runtime.scanner.active()}

    # --- Мастер настройки (этап E) -------------------------------------------------------

    # --- Сведения о хостах (этап D) -----------------------------------------------------

    @app.get(f"{API_PREFIX}/hosts-info", dependencies=auth)
    def hosts_info() -> dict:
        if runtime.host_info is None:
            return {"items": {}, "fetching": []}
        return runtime.host_info.snapshot()

    @app.post(f"{API_PREFIX}/hosts/{{iid}}/info/request", dependencies=auth)
    def host_info_request(iid: str, body: dict | None = None) -> dict:
        from protocol.hosts import split_host_ref

        if split_host_ref(iid)[0] is None:
            store.get(iid)  # 404 для неизвестного хоста
        elif runtime.node_clients.resolve(iid)[2] is None:
            raise NotFound("Хост ноды не найден или нода не подключена")
        body = body or {}
        started = runtime.request_host_info(iid, force=bool(body.get("force")), max_age=body.get("max_age"))
        snap = runtime.host_info.get(iid) if runtime.host_info else None
        return {"started": started, "info": snap.to_dict() if snap is not None else None}

    # --- Настройки KDE (этап D) -----------------------------------------------------------

    @app.get(f"{API_PREFIX}/kde/catalog", dependencies=auth)
    def kde_catalog() -> dict:
        from core.hosts.kde.schema import catalog_status

        return {"entries": catalog_status()}

    @app.post(f"{API_PREFIX}/hosts/{{iid}}/kde/sessions", status_code=202, dependencies=auth)
    def kde_open(iid: str, request: Request) -> dict:
        client_id = (request.headers.get(CLIENT_ID_HEADER) or "").strip()
        if not client_id:
            raise Invalid(f"Нужен заголовок {CLIENT_ID_HEADER}")
        if not runtime.has_stream(client_id):
            raise Conflict("Сначала откройте поток событий", store.revision)
        return runtime.kde.open(client_id, iid)

    @app.get(f"{API_PREFIX}/kde/sessions/{{session_id}}", dependencies=auth)
    def kde_state(session_id: str, request: Request) -> dict:
        return runtime.kde.state(session_id, (request.headers.get(CLIENT_ID_HEADER) or "").strip() or None)

    @app.delete(f"{API_PREFIX}/kde/sessions/{{session_id}}", dependencies=auth)
    def kde_close(session_id: str, request: Request) -> dict:
        return {"closed": runtime.kde.close(session_id, (request.headers.get(CLIENT_ID_HEADER) or "").strip() or None)}

    @app.post(f"{API_PREFIX}/kde/sessions/{{session_id}}/{{action}}", dependencies=auth)
    def kde_action(session_id: str, action: str, request: Request, body: dict | None = None) -> dict:
        client_id = (request.headers.get(CLIENT_ID_HEADER) or "").strip() or None
        return runtime.kde.action(session_id, client_id, action, body or {})

    # --- Удалённая запись (этап D) ---------------------------------------------------------

    @app.post(f"{API_PREFIX}/hosts/{{iid}}/recording/sessions", status_code=202, dependencies=auth)
    def recording_open(iid: str, request: Request) -> dict:
        client_id = (request.headers.get(CLIENT_ID_HEADER) or "").strip()
        if not client_id:
            raise Invalid(f"Нужен заголовок {CLIENT_ID_HEADER}")
        if not runtime.has_stream(client_id):
            raise Conflict("Сначала откройте поток событий", store.revision)
        return runtime.recording.open(client_id, iid, client_user(request))

    @app.get(f"{API_PREFIX}/recording/sessions/{{session_id}}", dependencies=auth)
    def recording_state(session_id: str, request: Request) -> dict:
        return runtime.recording.state(session_id, (request.headers.get(CLIENT_ID_HEADER) or "").strip() or None)

    @app.delete(f"{API_PREFIX}/recording/sessions/{{session_id}}", dependencies=auth)
    def recording_close(session_id: str, request: Request) -> dict:
        client_id = (request.headers.get(CLIENT_ID_HEADER) or "").strip() or None
        return {"closed": runtime.recording.close(session_id, client_id)}

    @app.post(f"{API_PREFIX}/recording/sessions/{{session_id}}/{{action}}", dependencies=auth)
    def recording_action(session_id: str, action: str, request: Request, body: dict | None = None) -> dict:
        client_id = (request.headers.get(CLIENT_ID_HEADER) or "").strip() or None
        return runtime.recording.action(session_id, client_id, action, body or {})

    @app.get(f"{API_PREFIX}/recording/local", dependencies=auth)
    def recording_local() -> dict:
        return {"items": runtime.local_recording.state()}

    @app.delete(f"{API_PREFIX}/hosts/{{iid}}/recording/local", dependencies=auth)
    def recording_local_stop(iid: str) -> dict:
        return {"stopped": runtime.local_recording.stop(iid)}

    # --- Редактор политик Polkit (этап D) -------------------------------------------------

    @app.get(f"{API_PREFIX}/polkit/permissions", dependencies=auth)
    def polkit_permissions() -> dict:
        return runtime.polkit.permissions()

    @app.post(f"{API_PREFIX}/hosts/{{iid}}/polkit/load", status_code=202, dependencies=auth)
    def polkit_load(iid: str, request: Request) -> dict:
        client_id = (request.headers.get(CLIENT_ID_HEADER) or "").strip()
        if not client_id:
            raise Invalid(f"Нужен заголовок {CLIENT_ID_HEADER}")
        if not runtime.has_stream(client_id):
            raise Conflict("Сначала откройте поток событий", store.revision)
        return runtime.polkit.load(client_id, iid)

    @app.post(f"{API_PREFIX}/polkit/{{load_id}}/cancel", dependencies=auth)
    def polkit_cancel(load_id: str) -> dict:
        return {"cancelled": runtime.polkit.cancel(load_id)}

    @app.post(f"{API_PREFIX}/hosts/{{iid}}/polkit/save", dependencies=auth)
    def polkit_save(iid: str, body: dict) -> dict:
        return runtime.polkit.save(iid, body)

    @app.post(f"{API_PREFIX}/polkit/command", dependencies=auth)
    def polkit_command(body: dict) -> dict:
        return runtime.polkit.command(body)

    # --- Карточка устройства (этап D) -----------------------------------------------------

    # --- Обновления программы (окно «О программе») -----------------------------------------

    @app.get(f"{API_PREFIX}/updates", dependencies=auth)
    def updates_check() -> dict:
        """Версии на GitHub Releases; сеть недоступна - fallback_url или молчание (до ~25 с)."""
        return runtime.updates.check()

    @app.post(f"{API_PREFIX}/updates/download", status_code=202, dependencies=auth)
    def updates_download(request: Request) -> dict:
        client_id = (request.headers.get(CLIENT_ID_HEADER) or "").strip()
        if not client_id:
            raise Invalid(f"Нужен заголовок {CLIENT_ID_HEADER}")
        if not runtime.has_stream(client_id):
            # Ход и итог приходят событиями: без потока клиент их не получит.
            raise Conflict("Сначала откройте поток событий", store.revision)
        return runtime.updates.start(client_id, client_user(request))

    @app.delete(f"{API_PREFIX}/updates/download", dependencies=auth)
    def updates_cancel(request: Request) -> dict:
        client_id = (request.headers.get(CLIENT_ID_HEADER) or "").strip()
        return {"cancelled": runtime.updates.cancel_client(client_id)}

    @app.get(f"{API_PREFIX}/device-info/catalog", dependencies=auth)
    def device_info_catalog() -> dict:
        from core.hosts.device_info.service import catalog

        return catalog()

    @app.get(f"{API_PREFIX}/hosts/{{iid}}/device-info", dependencies=auth)
    def device_info_cached(iid: str) -> dict:
        from protocol.hosts import split_host_ref

        if split_host_ref(iid)[0] is not None:
            # Хост удалённой ноды: кэш и адрес SSH - у ноды-владельца.
            return runtime.node_clients.device_info_cached(iid)
        return {**runtime.device_info.cached(iid), "endpoint": runtime.device_info.endpoint(iid)}

    @app.post(f"{API_PREFIX}/hosts/{{iid}}/device-info", status_code=202, dependencies=auth)
    def device_info_start(iid: str, body: dict, request: Request) -> dict:
        client_id = (request.headers.get(CLIENT_ID_HEADER) or "").strip()
        if not client_id:
            raise Invalid(f"Нужен заголовок {CLIENT_ID_HEADER}")
        if not runtime.has_stream(client_id):
            # Разделы и ход приходят событиями: без потока клиент их не получит.
            raise Conflict("Сначала откройте поток событий", store.revision)
        from protocol.hosts import split_host_ref

        names = body.get("names")
        profile = str(body.get("profile") or "full")
        chosen = [str(n) for n in names] if isinstance(names, list) else None
        if split_host_ref(iid)[0] is not None:
            # Хост удалённой ноды: собирает нода, события приходят под составным iid.
            return runtime.node_clients.device_info_start(client_id, iid, profile, chosen)
        return runtime.device_info.start(client_id, iid, profile, chosen)

    @app.post(f"{API_PREFIX}/device-info/{{request_id}}/release", dependencies=auth)
    def device_info_release(request_id: str, request: Request) -> dict:
        client_id = (request.headers.get(CLIENT_ID_HEADER) or "").strip()
        return {"released": runtime.device_info.release(request_id, client_id)
                or runtime.node_clients.device_info_release(request_id, client_id)}

    @app.get(f"{API_PREFIX}/device-info/snapshots", dependencies=auth)
    def device_info_snapshots() -> dict:
        return {"snapshots": runtime.device_info.snapshots()}

    @app.post(f"{API_PREFIX}/device-info/report", dependencies=auth)
    def device_info_report(body: dict, request: Request) -> dict:
        try:
            return runtime.device_info.report(body, client_user(request))
        except OSError as error:
            raise Invalid(f"Не удалось сохранить отчёт ({type(error).__name__}). Проверьте путь и права записи.") from None

    @app.post(f"{API_PREFIX}/device-info/compare", dependencies=auth)
    def device_info_compare(body: dict) -> dict:
        return runtime.device_info.compare(body)

    @app.get(f"{API_PREFIX}/setup/status", dependencies=auth)
    def setup_status() -> dict:
        return runtime.setup.status()

    @app.get(f"{API_PREFIX}/setup/snapshot", dependencies=auth)
    def setup_snapshot() -> dict:
        return runtime.setup.snapshot()

    @app.post(f"{API_PREFIX}/setup/ssh-public", dependencies=auth)
    def setup_ssh_public(body: dict) -> dict:
        return runtime.setup.ssh_public_key(str(body.get("name") or ""))

    @app.post(f"{API_PREFIX}/setup/commit", dependencies=auth)
    def setup_commit(body: dict) -> dict:
        try:
            return runtime.setup.commit(body)
        except ValueError as error:
            raise Invalid(str(error)) from None

    @app.post(f"{API_PREFIX}/setup/install", status_code=202, dependencies=auth)
    def setup_install(body: dict, request: Request) -> dict:
        client_id = (request.headers.get(CLIENT_ID_HEADER) or "").strip()
        if not client_id:
            raise Invalid(f"Нужен заголовок {CLIENT_ID_HEADER}")
        if not runtime.has_stream(client_id):
            # Ход установки приходит событиями: без потока клиент его не получит.
            raise Conflict("Сначала откройте поток событий", store.revision)
        return runtime.setup_install.start(client_id, body)

    @app.post(f"{API_PREFIX}/setup/install/{{install_id}}/cancel", dependencies=auth)
    def setup_install_cancel(install_id: str, request: Request) -> dict:
        client_id = (request.headers.get(CLIENT_ID_HEADER) or "").strip() or None
        return {"cancelled": runtime.setup_install.cancel(install_id, client_id)}

    @app.post(f"{API_PREFIX}/setup/prepare/check", dependencies=auth)
    def setup_prepare_check(body: dict) -> dict:
        return runtime.setup_install.check_prepare(body)

    @app.get(f"{API_PREFIX}/setup/local-packages", dependencies=auth)
    def setup_local_packages() -> dict:
        from core.setup.preparation import local_krfb_packages

        return {"packages": local_krfb_packages()}

    # --- Обмен файлами (SFTP) и терминал окна ---------------------------------------

    def client_user(request: Request) -> SessionUser | None:
        """Пользователь, у которого запущен клиент (для ядра от root): от его имени создаются файлы."""
        return principal.owner(request.headers.get(session_user.CLIENT_UID_HEADER))

    def sftp_client(request: Request) -> str:
        client_id = (request.headers.get(CLIENT_ID_HEADER) or "").strip()
        if not client_id:
            raise Invalid(f"Нужен заголовок {CLIENT_ID_HEADER}")
        return client_id

    @app.post(f"{API_PREFIX}/sftp/sessions", status_code=202, dependencies=auth)
    def sftp_open(body: SftpOpen, request: Request) -> dict:
        client_id = sftp_client(request)
        if not runtime.has_stream(client_id):
            # Итог подключения приходит событием: без потока клиент его не получит.
            raise Conflict("Сначала откройте поток событий", store.revision)
        return runtime.sftp.open(client_id, body.session_id, body.iid, owner=client_user(request))

    @app.delete(f"{API_PREFIX}/sftp/sessions/{{session_id}}", dependencies=auth)
    def sftp_close(session_id: str, request: Request) -> dict:
        return {"closed": runtime.sftp.close(session_id, sftp_client(request))}

    @app.post(f"{API_PREFIX}/sftp/sessions/{{session_id}}/list", dependencies=auth)
    def sftp_list(session_id: str, body: SftpList, request: Request) -> dict:
        return runtime.sftp.list_dir(session_id, sftp_client(request), body.path, body.remote, body.panel)

    @app.post(f"{API_PREFIX}/sftp/sessions/{{session_id}}/operations", status_code=202, dependencies=auth)
    def sftp_operation(session_id: str, body: SftpOperation, request: Request) -> dict:
        return runtime.sftp.start_operation(session_id, sftp_client(request), body.op_id, body.kind, body.options)

    @app.post(f"{API_PREFIX}/sftp/sessions/{{session_id}}/operations/{{op_id}}/cancel", dependencies=auth)
    def sftp_cancel(session_id: str, op_id: str, request: Request) -> dict:
        return {"cancelled": runtime.sftp.cancel_operation(session_id, sftp_client(request), op_id)}

    @app.post(f"{API_PREFIX}/sftp/sessions/{{session_id}}/conflicts/{{conflict_id}}", dependencies=auth)
    def sftp_conflict(session_id: str, conflict_id: str, body: SftpConflictAnswer, request: Request) -> dict:
        answered = runtime.sftp.answer_conflict(session_id, sftp_client(request), conflict_id, body.decision,
                                                body.apply_all)
        return {"answered": answered}

    @app.post(f"{API_PREFIX}/sftp/sessions/{{session_id}}/text/load", dependencies=auth)
    def sftp_text_load(session_id: str, body: SftpTextLoad, request: Request) -> dict:
        return runtime.sftp.load_text(session_id, sftp_client(request), body.path)

    @app.post(f"{API_PREFIX}/sftp/sessions/{{session_id}}/text/save", dependencies=auth)
    def sftp_text_save(session_id: str, body: SftpTextSave, request: Request) -> dict:
        return runtime.sftp.save_text(session_id, sftp_client(request), body.path, body.data, body.baseline,
                                      body.force)

    @app.post(f"{API_PREFIX}/sftp/sessions/{{session_id}}/terminal", dependencies=auth)
    def sftp_terminal_start(session_id: str, request: Request) -> dict:
        return runtime.sftp.start_terminal(session_id, sftp_client(request))

    @app.post(f"{API_PREFIX}/sftp/sessions/{{session_id}}/terminal/input", dependencies=auth)
    def sftp_terminal_input(session_id: str, body: TerminalInput, request: Request) -> dict:
        runtime.sftp.terminal_input(session_id, sftp_client(request), body.data)
        return {"ok": True}

    @app.post(f"{API_PREFIX}/sftp/sessions/{{session_id}}/terminal/resize", dependencies=auth)
    def sftp_terminal_resize(session_id: str, body: TerminalResize, request: Request) -> dict:
        runtime.sftp.terminal_resize(session_id, sftp_client(request), body.cols, body.rows)
        return {"ok": True}

    @app.delete(f"{API_PREFIX}/sftp/sessions/{{session_id}}/terminal", dependencies=auth)
    def sftp_terminal_stop(session_id: str, request: Request) -> dict:
        runtime.sftp.stop_terminal(session_id, sftp_client(request))
        return {"ok": True}

    @app.get(f"{API_PREFIX}/veyon/settings", dependencies=auth)
    def veyon_settings() -> dict:
        return settings_store.veyon_settings()

    @app.put(f"{API_PREFIX}/veyon/settings", dependencies=auth)
    def veyon_settings_update(body: VeyonSettingsUpdate) -> dict:
        return settings_store.set_veyon(body.model_dump())

    @app.get(f"{API_PREFIX}/veyon/config", dependencies=auth)
    def veyon_config() -> dict:
        # Несколько вызовов veyon-cli: окно загружает их в фоне.
        return admin.snapshot()

    @app.get(f"{API_PREFIX}/veyon/groups", dependencies=auth)
    def veyon_groups() -> dict:
        return {"groups": admin.list_user_groups(include_domain=True)}

    @app.post(f"{API_PREFIX}/veyon/diagnostics", dependencies=auth)
    def veyon_diagnostics(body: VeyonDiagnostics) -> dict:
        return {"lines": admin.diagnostics(body.webapi_url, body.port, body.key_name)}

    def _veyon_admin(body: VeyonAdminOperation, owner: SessionUser | None = None):
        name, key_type, path = body.name or "", body.type or "", body.path or ""
        operations = {
            "webapi_enabled": lambda: admin.set_webapi_enabled(bool(body.enabled)),
            "webapi_port": lambda: admin.set_webapi_port(int(body.port or 0)),
            "connection_limit": lambda: admin.set_webapi_connection_limit(int(body.limit or 0)),
            "auth_key_file": admin.set_auth_method_key_file,
            "service_start": admin.start_service,
            "service_stop": admin.stop_service,
            "service_restart": admin.restart_service,
            "service_register": admin.register_service,
            "service_unregister": admin.unregister_service,
            "key_create": lambda: admin.create_auth_key(name),
            "key_delete": lambda: admin.delete_auth_key_single(name, key_type),
            "key_export": lambda: admin.export_auth_key(name, key_type, path, owner),
            "key_import": lambda: admin.import_auth_key(name, key_type, path),
            "key_extract": lambda: admin.extract_public_key(name),
            "key_group": lambda: admin.set_key_access_group(name, key_type, body.group or ""),
        }
        operation = operations.get(body.op)
        if operation is None:
            raise Invalid(f"Неизвестная операция Veyon: {body.op}")
        return operation()

    @app.post(f"{API_PREFIX}/veyon/admin", dependencies=auth)
    def veyon_admin(body: VeyonAdminOperation, request: Request) -> dict:
        if body.op == "connection_limit" and body.limit not in (32, 64, 128, 256, 512, 1024):
            raise Invalid("Лимит соединений WebAPI: 32, 64, 128, 256, 512 или 1024")
        outcome = _veyon_admin(body, client_user(request))
        if outcome.ok and body.op == "connection_limit" and body.persist:
            # Применённый лимит хранится и в settings.json (монитор пулов, окно миниатюр).
            settings_store.set_veyon({"webapi_connection_limit": body.limit})
        if outcome.ok and body.op.startswith("service_"):
            veyon.invalidate_installed_cache()
        data = outcome.to_dict()
        data["permission"] = not outcome.ok and is_permission_error(outcome.error)
        return data

    @app.post(f"{API_PREFIX}/hosts/{{iid}}/veyon/remote-access", dependencies=auth)
    def veyon_remote_access(iid: str, body: VeyonRemoteAccess, request: Request) -> dict:
        host = store.get(iid)
        owner = (request.headers.get(CLIENT_ID_HEADER) or "").strip()
        if veyon.settings.transport == "native":
            # Окно VNC программы через туннель ядра (`/hosts/{iid}/vnc/tunnel?source=veyon`).
            if body.mode not in ("view", "control"):
                raise Invalid(f"Неизвестный режим доступа: {body.mode}")
            return {"ok": True, "error": "", "detail": "", "viewer": "tunnel"}
        if runtime.service_mode:
            # Служба без рабочего стола: окно Veyon запускает клиент этой командой.
            if body.mode not in ("view", "control"):
                raise Invalid(f"Неизвестный режим доступа: {body.mode}")
            return {"ok": True, "launch": veyon.cli_gui() + ["remoteaccess", body.mode, str(host.get("host") or "")]}
        return veyon.start_remote_access(str(host.get("host") or ""), body.mode, owner).to_dict()

    @app.post(f"{API_PREFIX}/features/run", status_code=202, dependencies=auth)
    def features_run(body: FeatureRun, request: Request) -> dict:
        client_id = (request.headers.get(CLIENT_ID_HEADER) or "").strip()
        if not client_id:
            raise Invalid(f"Нужен заголовок {CLIENT_ID_HEADER}")
        if not runtime.has_stream(client_id):
            # Итоги приходят событиями: без потока клиент их не получит.
            raise Conflict("Сначала откройте поток событий", store.revision)
        return runtime.features.run(client_id, body.feature, body.iids, body.args, body.batch_id)

    def is_node_ref(iid: str) -> bool:
        from protocol.hosts import split_host_ref

        return split_host_ref(iid)[0] is not None

    @app.get(f"{API_PREFIX}/hosts/{{iid}}/vnc", dependencies=auth)
    def host_vnc(iid: str, source: str = "vnc") -> dict:
        # Окно VNC: адрес, порт хоста или общий, пароль; подключение всегда идёт туннелем ядра.
        # Хост ноды - через туннель ядра (`tunnel`): его сеть программе недоступна.
        # Veyon Server хоста (`source=veyon`) - тоже через туннель: рукопожатие Veyon ведёт ядро.
        if source not in ("vnc", "veyon"):
            raise Invalid(f"Неизвестный источник: {source}")
        if is_node_ref(iid):
            return runtime.node_clients.vnc_params(iid)
        if source == "veyon":
            host = store.get(iid)
            return {"iid": iid, "name": host.get("name") or "", "host": str(host.get("host") or ""),
                    "port": veyon.endpoint().server_port, "password": "", "tunnel": True, "source": "veyon"}
        from core.services.vnc_host import host_vnc_endpoint

        # Экран своего хоста - тоже туннелем: TLS с ключом ядра ведёт ядро, пароль нужен окну только для
        # сервера без TLS. Хост ручного сеанса Recovery в списке не значится.
        host = runtime.partitions.manual_host(iid) or store.get(iid)
        return {"iid": iid, "name": host.get("name") or "", **host_vnc_endpoint(host, settings_store.vnc()),
                "tunnel": True, "source": SCREEN_SOURCE}

    async def veyon_window_tunnel(ws: WebSocket, iid: str) -> None:
        """Окно VNC программы к Veyon Server хоста: рукопожатие в пуле, затем поток RFB."""
        from core.nodes.tunnel import CLOSE_FORBIDDEN, CLOSE_NOT_FOUND, CLOSE_UNAVAILABLE, close_reason
        from core.veyon.native import serve_window
        from core.veyon.rfb_bridge import VeyonAccessControlError, VeyonAuthError, VeyonRFBError

        try:
            address = str(store.get(iid).get("host") or "")
        except NotFound:
            await ws.close(code=CLOSE_NOT_FOUND, reason="Хост не найден")
            return
        if not address:
            await ws.close(code=CLOSE_NOT_FOUND, reason="У хоста нет адреса")
            return
        # Имя для правил доступа Veyon и окна подтверждения - пользователь программы.
        user = principal.owner(ws.headers.get(session_user.CLIENT_UID_HEADER))
        username = user.name if user is not None else ""
        try:
            handshake = veyon.window_handshake(address, username)
        except VeyonAuthError as error:
            await ws.close(code=CLOSE_FORBIDDEN, reason=close_reason(f"Вход Veyon отклонён: {error}"))
            return
        # Рукопожатие (с окном подтверждения на хосте до 15 с) идёт в потоке. Окно до ответа
        # ядра ничего не шлёт: любое сообщение от него здесь - уход (закрытие, переподключение).
        # Тогда рукопожатие прерывается, а не держит соединение и окно подтверждения на хосте.
        connecting = asyncio.ensure_future(asyncio.to_thread(handshake.connect))
        leaving = asyncio.ensure_future(ws.receive())
        try:
            await asyncio.wait({connecting, leaving}, return_when=asyncio.FIRST_COMPLETED)
        finally:
            if not connecting.done():
                handshake.cancel()
            leaving.cancel()
            with contextlib.suppress(asyncio.CancelledError, Exception):
                await leaving
        if not connecting.done() or leaving.done() and not leaving.cancelled():
            # Окно ушло раньше ответа сервера: дождаться прерванного потока и закрыть сокет,
            # если рукопожатие всё же успело завершиться.
            with contextlib.suppress(Exception):
                sock, _ = await connecting
                with contextlib.suppress(OSError):
                    sock.close()
            with contextlib.suppress(Exception):
                await ws.close()
            return
        try:
            sock, server_init = connecting.result()
        except VeyonAuthError as error:
            await ws.close(code=CLOSE_FORBIDDEN, reason=close_reason(f"Вход Veyon отклонён: {error}"))
            return
        except VeyonAccessControlError as error:
            await ws.close(code=CLOSE_FORBIDDEN, reason=close_reason(f"Доступ запрещён на хосте: {error}"))
            return
        except (VeyonRFBError, OSError) as error:
            await ws.close(code=CLOSE_UNAVAILABLE, reason=close_reason(f"Нет связи с Veyon Server: {error}"))
            return
        try:
            if await serve_window(ws, sock, server_init):
                await ws.close(code=1000)
        except Exception as error:  # noqa: BLE001 - обрыв любой стороны завершает поток
            log.debug("Окно Veyon %s: %s", iid, error)
        finally:
            with contextlib.suppress(OSError):
                sock.close()
            with contextlib.suppress(Exception):
                await ws.close()

    async def host_screen_tunnel(ws: WebSocket, iid: str) -> None:
        """Окно VNC к экрану своего хоста: на порту VNC сейчас система, консоль DNO Recovery или установщик ISO.
        TLS с ключом ядра (экран без пароля), без TLS - прежний вход по паролю, его ведёт окно. Сеанс Recovery
        (адрес хоста из него) и установщик отвечают только по TLS."""
        from core.hosts import screen
        from core.nodes.tunnel import CLOSE_NOT_FOUND, CLOSE_UNAVAILABLE, close_reason, relay_tcp

        session = runtime.partitions.agents.get(iid)
        recovery = session is not None and session.method == "recovery"
        try:
            host = runtime.partitions.manual_host(iid) or store.get(iid)
        except NotFound:
            await ws.close(code=CLOSE_NOT_FOUND, reason="Хост не найден")
            return
        address = (session.address if recovery and session is not None else "") or str(host.get("host") or "")
        port = screen.vnc_port(host, settings_store.document())
        if not address:
            await ws.close(code=CLOSE_UNAVAILABLE, reason="У хоста нет адреса")
            return
        try:
            reader, writer, banner, _tls = await screen.open_stream(address, port, iid, plain=not recovery)
        except (OSError, EOFError, ValueError, asyncio.IncompleteReadError) as error:
            await ws.close(code=CLOSE_UNAVAILABLE, reason=close_reason(f"{address}:{port}: {screen.error_text(error)}"))
            return
        try:
            await ws.send_bytes(banner)
            await relay_tcp(ws, reader, writer)
        except Exception as error:  # noqa: BLE001 - обрыв любой стороны завершает туннель
            log.debug("Экран %s: %s", iid, error)
        finally:
            writer.close()
            with contextlib.suppress(Exception):
                await ws.close()

    @app.websocket(f"{API_PREFIX}/hosts/{{ref}}/vnc/tunnel")
    async def host_vnc_tunnel(ws: WebSocket, ref: str) -> None:
        """Поток RFB окна VNC (двоичные сообщения как есть): к экрану своего хоста (core.hosts.screen), к хосту
        ноды через её сервер.

        `source=veyon` - к Veyon Server своего хоста: рукопожатие Veyon выполняет ядро."""
        from core.nodes.tunnel import CLOSE_NOT_FOUND, CLOSE_UNAVAILABLE, TunnelRefused, close_code, close_reason, relay_ws

        await ws.accept()
        if not token_matches(runtime.token, bearer_token(ws.headers.get("authorization"))):
            await ws.close(code=WS_CLOSE_UNAUTHORIZED, reason="unauthorized")
            return
        source = ws.query_params.get("source") or ""
        if source in ("", SCREEN_SOURCE) and not is_node_ref(ref):
            await host_screen_tunnel(ws, ref)
            return
        if ws.query_params.get("source") == "veyon" and not is_node_ref(ref):
            await veyon_window_tunnel(ws, ref)
            return
        if not is_node_ref(ref):
            await ws.close(code=CLOSE_NOT_FOUND, reason="Туннель только для хостов нод")
            return
        try:
            node, first = await runtime.node_clients.open_vnc_tunnel(ref)
        except TunnelRefused as error:
            await ws.close(code=close_code(error.code), reason=close_reason(error.reason))
            return
        except CoreError as error:
            await ws.close(code=CLOSE_NOT_FOUND if isinstance(error, NotFound) else CLOSE_UNAVAILABLE,
                           reason=close_reason(error.message))
            return
        try:
            await ws.send_bytes(first)
            if await relay_ws(ws, node):
                code = node.close_code
                await ws.close(code=close_code(code) if code not in (None, 1000) else 1000,
                               reason=close_reason(node.close_reason or ""))
        except Exception as error:  # noqa: BLE001 - обрыв любой стороны завершает туннель
            log.debug("Туннель VNC %s: %s", ref, error)
        finally:
            await node.close()
            with contextlib.suppress(Exception):
                await ws.close()

    @app.get(f"{API_PREFIX}/hosts/{{iid}}/terminal", dependencies=auth)
    def host_terminal(iid: str) -> dict:
        # Системный терминал запускает клиент: ему нужна только команда ssh.
        from core.hosts.terminal import ssh_terminal_command

        return ssh_terminal_command(Device.from_host(store.get(iid)))

    @app.post(f"{API_PREFIX}/hosts/{{iid}}/vnc/screens", dependencies=auth)
    def host_vnc_screens(iid: str, body: VncScreens) -> dict:
        if is_node_ref(iid):
            return runtime.node_clients.vnc_screens(iid, body.width, body.height)
        device = Device.from_host(store.get(iid))
        rects = vnc_host.detect_screens(device, body.width, body.height)
        return {"screens": [list(rect) for rect in rects]}

    @app.post(f"{API_PREFIX}/hosts/{{iid}}/vnc/password", dependencies=auth)
    def host_vnc_password(iid: str, body: VncPassword) -> dict:
        if is_node_ref(iid):
            return runtime.node_clients.vnc_action(iid, "krfb_password", {"password": body.password})
        device = Device.from_host(store.get(iid))
        return vnc_host.change_password(device, body.password).to_dict()

    @app.post(f"{API_PREFIX}/hosts/{{iid}}/vnc/restart", dependencies=auth)
    def host_vnc_restart(iid: str) -> dict:
        if is_node_ref(iid):
            return runtime.node_clients.vnc_action(iid, "krfb_restart", {})
        device = Device.from_host(store.get(iid))
        return vnc_host.restart(device).to_dict()

    @app.post(f"{API_PREFIX}/commands/ansible-parse", dependencies=auth)
    def commands_ansible_parse(body: AnsibleParse) -> dict:
        # Сбой разбора - ошибка в результате, а не отказ запроса: окно покажет её в сводке.
        try:
            return parse_ansible_yaml(body.text, body.base_dir, ImportOptions(**body.options.model_dump()))
        except Exception as exc:  # noqa: BLE001
            log.exception("Разбор Ansible")
            return {"tasks": [], "warnings": [], "info": [], "skipped": [],
                    "errors": [f"Ошибка разбора: {exc}"], "stats": {}}

    @app.post(f"{API_PREFIX}/text/highlight", dependencies=auth)
    def text_highlight(body: TextHighlight) -> dict:
        if body.language not in LANGUAGES:
            raise Invalid(f"Неизвестный язык подсветки: {body.language}")
        return {"language": body.language, "lines": highlight_lines(body.language, body.text)}

    @app.post(f"{API_PREFIX}/jobs", status_code=201, dependencies=auth)
    def job_start(body: JobStart, request: Request) -> dict:
        client_id = (request.headers.get(CLIENT_ID_HEADER) or "").strip()
        job_id = jobs.start(body.task, body.hosts, body.params, body.job_id, client_id=client_id,
                            owner=client_user(request))
        return {"job_id": job_id}

    @app.post(f"{API_PREFIX}/local-runs/{{run_id}}/output", dependencies=auth)
    def local_run_output(run_id: str, body: dict) -> dict:
        from core.commands.local_delegate import delegate

        hub = delegate()
        if hub is None:
            raise Invalid("Ядро выполняет локальные команды само")
        hub.output(run_id, str(body.get("text") or ""))
        return {"ok": True}

    @app.post(f"{API_PREFIX}/local-runs/{{run_id}}/finish", dependencies=auth)
    def local_run_finish(run_id: str, body: dict) -> dict:
        from core.commands.local_delegate import delegate

        hub = delegate()
        if hub is None:
            raise Invalid("Ядро выполняет локальные команды само")
        hub.finish(run_id, bool(body.get("success")), str(body.get("error") or ""))
        return {"ok": True}

    @app.get(f"{API_PREFIX}/jobs/current", dependencies=auth)
    def job_current() -> dict:
        return {"job": jobs.current()}

    @app.post(f"{API_PREFIX}/jobs/{{job_id}}/cancel", dependencies=auth)
    def job_cancel(job_id: str) -> dict:
        return {"cancelled": jobs.cancel(job_id)}

    @app.post(f"{API_PREFIX}/jobs/{{job_id}}/input", dependencies=auth)
    def job_input(job_id: str, body: JobInput) -> dict:
        return {"sent": jobs.send_input(job_id, body.iid, body.text)}

    @app.get(f"{API_PREFIX}/jobs/{{job_id}}/output/{{iid}}", dependencies=auth)
    def job_output(job_id: str, iid: str) -> dict:
        return {"output": jobs.output(job_id, iid)}

    # --- Поток событий ---------------------------------------------------------

    @app.websocket(f"{API_PREFIX}/events")
    async def events(ws: WebSocket, since: int | None = None) -> None:
        await ws.accept()
        presented = bearer_token(ws.headers.get("authorization"))
        if not token_matches(runtime.token, presented):
            await ws.close(code=WS_CLOSE_UNAUTHORIZED, reason="unauthorized")
            return
        hub = runtime.hub
        client_id = (ws.headers.get(CLIENT_ID_HEADER) or "").strip()
        try:
            client_pid = int((ws.headers.get(CLIENT_PID_HEADER) or "0").strip())
        except ValueError:
            client_pid = 0
        sub, backlog, seq = hub.subscribe(asyncio.get_running_loop(), since)
        if client_id:
            runtime.client_stream_opened(client_id, client_pid or None)
        try:
            await ws.send_json(
                {
                    "seq": seq,
                    "type": EventType.HELLO,
                    "ts": time.time(),
                    "data": {
                        "instance_id": runtime.instance_id,
                        "seq": seq,
                        "revisions": {"hosts": store.revision},
                    },
                }
            )
            if backlog is None:
                await ws.send_json(
                    {"seq": seq, "type": EventType.RESYNC, "ts": time.time(), "data": {}}
                )
            else:
                for event in backlog:
                    await ws.send_json(event)

            async def pump() -> None:
                while True:
                    event = await sub.queue.get()
                    if event is CLOSE_EVENT:
                        await ws.close(code=1001, reason="core shutdown")
                        return
                    if sub.overflowed:
                        await ws.close(code=WS_CLOSE_OVERFLOW, reason="overflow")
                        return
                    await ws.send_json(event)

            async def drain_input() -> None:
                # Клиент ничего не шлёт; чтение нужно, чтобы заметить отключение.
                while True:
                    await ws.receive_text()

            tasks = [asyncio.ensure_future(pump()), asyncio.ensure_future(drain_input())]
            try:
                await asyncio.wait(tasks, return_when=asyncio.FIRST_COMPLETED)
            finally:
                for task in tasks:
                    task.cancel()
                for task in tasks:
                    with contextlib.suppress(asyncio.CancelledError, Exception):
                        await task
        except (WebSocketDisconnect, RuntimeError):
            pass
        finally:
            hub.unsubscribe(sub)
            if client_id:
                runtime.client_stream_closed(client_id)

    return app
