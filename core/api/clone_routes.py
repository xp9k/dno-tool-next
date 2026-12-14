"""Маршруты инструмента «Клонирование разделов» (/clone/*)."""

from __future__ import annotations

from fastapi import FastAPI, Request

from core.errors import Conflict, Invalid
from protocol import API_PREFIX
from protocol.models import CLIENT_ID_HEADER


def register_clone_routes(app: FastAPI, runtime, auth: list, owner=lambda request: None) -> None:
    """owner(request) - пользователь программы: файлы образов пишутся и читаются от его имени."""
    def client(request: Request) -> str:
        client_id = (request.headers.get(CLIENT_ID_HEADER) or "").strip()
        if not client_id:
            raise Invalid(f"Нужен заголовок {CLIENT_ID_HEADER}")
        if not runtime.has_stream(client_id):
            raise Conflict("Сначала откройте поток событий", runtime.store.revision)
        return client_id

    @app.post(f"{API_PREFIX}/clone/runs", status_code=202, dependencies=auth)
    def clone_start(request: Request, body: dict) -> dict:
        return runtime.clone.start(client(request), body, owner(request))

    @app.post(f"{API_PREFIX}/clone/images/open", dependencies=auth)
    def clone_image_open(request: Request, body: dict) -> dict:
        return runtime.clone.open_image(body.get("path"), owner(request))

    @app.get(f"{API_PREFIX}/clone/images/store", dependencies=auth)
    def clone_image_store(items: bool = True, isos: bool = False) -> dict:
        info = runtime.image_store.info()
        if items:
            info["items"] = runtime.image_store.items()
        if isos:
            info["isos"] = runtime.image_store.isos()
        return info

    @app.post(f"{API_PREFIX}/clone/images/check", dependencies=auth)
    def clone_image_check(request: Request, body: dict) -> dict:
        return runtime.clone.check_image_file(body.get("path"), owner(request))

    @app.post(f"{API_PREFIX}/clone/plan", dependencies=auth)
    def clone_plan(body: dict) -> dict:
        return runtime.clone.plan(body)

    @app.post(f"{API_PREFIX}/clone/runs/{{run_id}}/cancel", dependencies=auth)
    def clone_cancel(run_id: str, request: Request) -> dict:
        client_id = (request.headers.get(CLIENT_ID_HEADER) or "").strip() or None
        return {"cancelled": runtime.clone.cancel(run_id, client_id)}

    @app.get(f"{API_PREFIX}/clone/runs/{{run_id}}", dependencies=auth)
    def clone_run(run_id: str, request: Request) -> dict:
        client_id = (request.headers.get(CLIENT_ID_HEADER) or "").strip() or None
        return runtime.clone.run_state(run_id, client_id)
