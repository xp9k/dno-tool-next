"""Приложение веб-сервера управления (FastAPI): вход, файлы интерфейса и API для браузера.

Работает в процессе ядра и пользуется его службами напрямую (хосты, задания, Veyon,
миниатюры и т. д.), без отдельного HTTP-клиента к API ядра. Файлы интерфейса закрыты до
входа, открыты только страница входа, её скрипт и значок.
"""

from __future__ import annotations

import inspect
import logging
import threading
from contextlib import asynccontextmanager
from pathlib import Path
from typing import Any

from fastapi import Depends, FastAPI, HTTPException, Request
from fastapi.responses import FileResponse, JSONResponse, RedirectResponse, Response

from core.context import BindContextMiddleware
from core.web.auth import (
    COOKIE_NAME,
    CSRF_HEADER,
    INSECURE_TRANSPORT_MESSAGE,
    Session,
    SessionStore,
    authenticate,
    is_secure_transport,
    origin_allowed,
)
from core.web.config import load_web_config

log = logging.getLogger(__name__)

STATIC_DIR = Path(__file__).resolve().parent / "static"
PUBLIC_FILES = {"login.html", "login.js", "favicon.ico"}
# Страница экрана по ссылке ноды (токен vt одного хоста): файлы, открытые зрителю без входа.
VIEWER_FILES = {"vnc.html", "vnc.js", "network-errors.js", "lib/novnc.bundle.min.js"}
VIEWER_COOKIE = "dno_viewer"


def create_web_app(runtime: Any) -> FastAPI:
    @asynccontextmanager
    async def lifespan(app_: FastAPI):
        for callback in app_.state.on_startup:
            result = callback()
            if inspect.isawaitable(result):
                await result
        try:
            yield
        finally:
            app_.state.close()

    app = FastAPI(title="dno-tool web", docs_url=None, redoc_url=None, openapi_url=None, lifespan=lifespan)
    # Запросы выполняются в контексте runtime веба: терминал, файлы, карточка и задания берут из
    # него настройки SSH и учётные данные (в службе без привязки - NoContextError).
    app.add_middleware(BindContextMiddleware, ctx=runtime.ctx)
    app.state.on_startup = []
    app.state.on_shutdown = []
    closed = threading.Event()

    def close() -> None:
        """Освободить пулы и соединения приложения; повторный вызов ничего не делает.

        Нужна и сама по себе: приложение создаётся до запуска сервера, и если сервер не
        поднялся (занятый порт, ошибка HTTPS), остановка из lifespan не наступит никогда.
        """
        if closed.is_set():
            return
        closed.set()
        for callback in reversed(app.state.on_shutdown):
            try:
                callback()
            except Exception:  # noqa: BLE001 - остальные обработчики должны выполниться
                log.exception("Веб-сервер: ошибка при остановке")

    app.state.close = close

    cache: dict[str, Any] = {"signature": None, "config": None}

    def config():
        # Настройки веба нужны каждому запросу (проверка сессии): чтение раздела и
        # пользователей и расшифровка повторяются, только когда настройки изменились.
        signature = runtime.settings_store.signature()
        if signature is None or cache["signature"] != signature:
            cache["config"] = load_web_config(runtime.settings_store)
            cache["signature"] = signature
        return cache["config"]

    sessions = SessionStore(config)
    runtime.web_sessions = sessions

    def is_secure(request: Request) -> bool:
        # Secure только для HTTPS (свой или на обратном прокси): по http из локальной
        # сети браузер такой cookie не сохранил бы.
        return request.url.scheme == "https" or request.headers.get("x-forwarded-proto", "").lower() == "https"

    def current_session(request: Request) -> Session:
        session = sessions.resolve(request.cookies.get(COOKIE_NAME))
        if session is None:
            raise HTTPException(status_code=401, detail="Требуется вход")
        if request.method not in ("GET", "HEAD", "OPTIONS"):
            # Подделка запроса с чужого сайта не может выставить свой заголовок.
            if request.headers.get(CSRF_HEADER) != "1" or not origin_allowed(request.headers, config().public_url):
                raise HTTPException(status_code=403, detail="Запрос отклонён")
        return session

    def secure_session(request: Request) -> Session:
        """Сессия для оболочки и файлов: только HTTPS, этот же компьютер или внешний прокси с TLS."""
        session = current_session(request)
        client = request.client.host if request.client else None
        if not is_secure_transport(request.url.scheme, client, config().public_url):
            raise HTTPException(status_code=403, detail=INSECURE_TRANSPORT_MESSAGE)
        return session

    def viewer_token_valid(request: Request, iid: str) -> bool:
        """Токен страницы экрана (?vt=) для этого хоста, выданный сервером ноды."""
        from core.web.vnc_access import verify_vnc_access

        token = request.query_params.get("vt")
        return bool(token and iid and verify_vnc_access(token, iid))

    def viewer_or_session(request: Request, iid: str = "") -> Session | None:
        """Маршруты страницы экрана: сессия или токен vt этого хоста (тогда None)."""
        if request.query_params.get("vt"):
            if viewer_token_valid(request, iid):
                return None
            raise HTTPException(status_code=401, detail="Ссылка на экран устарела")
        return current_session(request)

    def viewer_cookie_valid(request: Request) -> bool:
        from core.web.vnc_access import verify_vnc_access

        iid, _, token = (request.cookies.get(VIEWER_COOKIE) or "").partition(":")
        return bool(iid and token and verify_vnc_access(token, iid))

    app.state.viewer_token_valid = viewer_token_valid
    app.state.viewer_or_session = viewer_or_session
    app.state.current_session = current_session
    app.state.secure_session = secure_session
    app.state.public_url = lambda: config().public_url
    app.state.sessions = sessions

    @app.exception_handler(HTTPException)
    async def http_error(_request: Request, error: HTTPException) -> JSONResponse:
        # Страницы интерфейса читают причину из поля detail.
        return JSONResponse({"detail": str(error.detail)}, status_code=error.status_code)

    @app.post("/api/login")
    async def login(request: Request) -> Response:
        if not origin_allowed(request.headers, config().public_url):
            raise HTTPException(status_code=403, detail="Запрос отклонён")
        try:
            body = await request.json()
        except ValueError:
            raise HTTPException(status_code=400, detail="Нужен JSON {username, password}") from None
        username = str(body.get("username") or "") if isinstance(body, dict) else ""
        password = str(body.get("password") or "") if isinstance(body, dict) else ""
        from starlette.concurrency import run_in_threadpool

        # Проверка в каталоге LDAP блокирует поток: выполняется в пуле.
        result = await run_in_threadpool(authenticate, config(), username, password)
        if result is None:
            raise HTTPException(status_code=401, detail="Неверный логин или пароль")
        owner, fingerprint = result
        token = sessions.create(owner, fingerprint)
        response = JSONResponse({"username": owner})
        response.set_cookie(COOKIE_NAME, token, httponly=True, samesite="strict", secure=is_secure(request), path="/")
        return response

    @app.post("/api/logout")
    def logout(request: Request) -> Response:
        sessions.drop(request.cookies.get(COOKIE_NAME))
        response = JSONResponse({"ok": True})
        response.delete_cookie(COOKIE_NAME, path="/")
        return response

    @app.get("/api/instance")
    def instance(request: Request) -> dict:
        """Сведения о себе для соседних ядер этого компьютера: кто занял порт (core.net.port_owner)."""
        from core.net.port_owner import is_loopback

        if not is_loopback(request.client.host if request.client else None):
            raise HTTPException(status_code=404, detail="Не найдено")
        return {**runtime.instance_info(), "role": "web"}

    @app.get("/api/session")
    def session_info(session: Session = Depends(current_session)) -> dict:
        return {"username": session.owner}

    @app.get("/api/session/ticket/{token}")
    def redeem_ticket(token: str, request: Request) -> Response:
        """Вход по одноразовой ссылке программы: cookie сессии и переход на страницу билета."""
        redeemed = sessions.redeem_ticket(token)
        if redeemed is None:
            return RedirectResponse("/login.html", status_code=303)
        session_token, target = redeemed
        response = RedirectResponse(target, status_code=303)
        response.headers["Cache-Control"] = "no-store"
        response.set_cookie(COOKIE_NAME, session_token, httponly=True, samesite="strict", secure=is_secure(request),
                            path="/")
        return response

    from core.web.routes import register_routes

    register_routes(app, runtime, current_session)
    register_tool_routes(app, runtime, current_session, secure_session, lambda: config().public_url)

    @app.get("/")
    def index(request: Request) -> Response:
        if sessions.resolve(request.cookies.get(COOKIE_NAME)) is None:
            return RedirectResponse("/login.html", status_code=303)
        return FileResponse(STATIC_DIR / "index.html", headers={"Cache-Control": "no-store"})

    @app.get("/{path:path}")
    def static_file(path: str, request: Request) -> Response:
        # Файлы интерфейса закрыты до входа; новый файл закрыт по умолчанию.
        target = (STATIC_DIR / path).resolve()
        if STATIC_DIR not in target.parents or not target.is_file():
            raise HTTPException(status_code=404, detail="Не найдено")
        viewer_cookie = None
        if path not in PUBLIC_FILES and sessions.resolve(request.cookies.get(COOKIE_NAME)) is None:
            iid = request.query_params.get("iid", "")
            if path == "vnc.html" and viewer_token_valid(request, iid):
                # Ссылка ноды: cookie зрителя открывает файлы страницы экрана, не больше.
                viewer_cookie = f"{iid}:{request.query_params.get('vt')}"
            elif not (path in VIEWER_FILES and viewer_cookie_valid(request)):
                if path.endswith(".html"):
                    return RedirectResponse("/login.html", status_code=303)
                raise HTTPException(status_code=401, detail="Требуется вход")
        response = FileResponse(target, headers={"Cache-Control": "no-cache"})
        if viewer_cookie is not None:
            response.set_cookie(VIEWER_COOKIE, viewer_cookie, max_age=900, httponly=True, samesite="strict",
                                secure=is_secure(request), path="/")
        return response

    return app


def device_of(runtime: Any, iid: str) -> Any:
    """Устройство для SSH по iid или None, если хоста нет в списке."""
    from core.commands.device import Device
    from core.errors import NotFound

    try:
        return Device.from_host(runtime.store.get(iid))
    except NotFound:
        return None


def register_tool_routes(app: FastAPI, runtime: Any, current_session: Any, secure_session: Any,
                         public_url: Any) -> None:
    """Инструменты рабочего стола: файлы, карточка устройства, сканер, пинг, ресурсы, камеры, задания агентов."""
    from core.web.agent_jobs_api import install_agent_jobs_routes
    from core.web.camera_api import install_camera_routes
    from core.web.desktop_api import install_desktop_routes
    from core.web.device_info_api import install_device_info_routes
    from core.web.files_api import install_files_routes
    from core.web.scanner_api import install_scanner_routes

    def device(iid: str) -> Any:
        return device_of(runtime, iid)

    def endpoint(iid: str) -> str:
        return runtime.device_info.endpoint(iid)

    shutdowns = [
        install_files_routes(app, device, secure_session, public_url),
        install_device_info_routes(app, device, endpoint, current_session),
        install_desktop_routes(app, runtime, current_session, lambda: runtime.settings.thread_count),
        install_scanner_routes(app, runtime, current_session),
        install_camera_routes(app, runtime, current_session),
        install_agent_jobs_routes(app, runtime, current_session),
    ]
    app.state.on_shutdown.extend(shutdowns)
