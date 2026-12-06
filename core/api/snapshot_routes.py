"""Маршруты инструмента «Снимки ФС» (`/snapshots/runs`)."""

from __future__ import annotations

from fastapi import FastAPI, Request

from core.errors import Conflict, Invalid
from core.hosts.snapshots import profiles
from protocol import API_PREFIX
from protocol.models import CLIENT_ID_HEADER


def register_snapshot_routes(app: FastAPI, runtime, auth: list, owner=None) -> None:
    """owner(request) - пользователь программы: от его имени пишутся и читаются архивы папок."""

    def user(request: Request):
        return owner(request) if owner is not None else None

    def client(request: Request) -> str:
        client_id = (request.headers.get(CLIENT_ID_HEADER) or "").strip()
        if not client_id:
            raise Invalid(f"Нужен заголовок {CLIENT_ID_HEADER}")
        if not runtime.has_stream(client_id):
            raise Conflict("Сначала откройте поток событий", runtime.store.revision)
        return client_id

    @app.post(f"{API_PREFIX}/snapshots/runs", status_code=202, dependencies=auth)
    def snapshots_start(request: Request, body: dict) -> dict:
        client_id = client(request)
        items = body.get("items")
        options = body.get("options") or {}
        if not isinstance(items, list):
            raise Invalid("items - список")
        if not isinstance(options, dict):
            raise Invalid("options - объект")
        return runtime.snapshots.start(client_id, str(body.get("run_id") or ""), str(body.get("action") or ""),
                                       items, options, user(request))

    @app.post(f"{API_PREFIX}/snapshots/runs/{{run_id}}/cancel", dependencies=auth)
    def snapshots_cancel(run_id: str, request: Request) -> dict:
        client_id = (request.headers.get(CLIENT_ID_HEADER) or "").strip() or None
        return {"cancelled": runtime.snapshots.cancel(run_id, client_id)}

    @app.get(f"{API_PREFIX}/snapshots/archives", dependencies=auth)
    def snapshots_archives(request: Request, directory: str = "") -> dict:
        return {"items": profiles.list_archives(directory, user(request))}

    @app.post(f"{API_PREFIX}/snapshots/archives/delete", dependencies=auth)
    def snapshots_archives_delete(request: Request, body: dict) -> dict:
        paths = body.get("paths")
        if not isinstance(paths, list):
            raise Invalid("paths - список")
        return {"deleted": profiles.delete_archives(paths, user(request))}
