"""Сервер агентов хостов: HTTPS на `agents.listen_port` в процессе ядра.

Агенты подключаются сами: TLS 1.3 с сертификатом из ключа сервера (`core.nodes.transport`),
агент сверяет SHA-256 сертификата с закреплённым при регистрации до отправки данных.
Маршруты (`/api/agent/v1`):
- `GET /hello` - версия протокола;
- `POST /enroll` {ticket | enroll_secret, identity} - регистрация, ответ {agent_id, token, config};
- `POST /report` {seq, identity} с `Authorization: Agent <id>:<токен>` -
  ответ {state, interval_sec, reassign?, jobs?};
- `GET /jobs/{id}/package` - RPM для активного обновления (base64);
- `POST /jobs/{id}` {seq, output, done, code, error} - порция вывода и итог задания, ответ {cancel}.
Ошибка - {"error": {code, message, ...}} со статусом (401 - агент не зарегистрирован, 403 - отклонён,
429 - слишком часто, заголовок Retry-After).
"""

from __future__ import annotations

import logging
import threading
from typing import Any, Callable

from fastapi import FastAPI, Request
from fastapi.exceptions import RequestValidationError
from fastapi.responses import JSONResponse
from starlette.types import ASGIApp, Message, Receive, Scope, Send

from core.context import BindContextMiddleware, CtxThread
from core.errors import CoreError
from core.net.port_owner import suggested_port

log = logging.getLogger(__name__)

STATE_EVENT = "agents.server"
PROTOCOL_VERSION = 1
PREFIX = "/api/agent/v1"
MAX_REQUEST_BYTES = 8 * 1024 * 1024


class BodyLimitMiddleware:
    """Ограничить тело до разбора JSON, включая запросы без Content-Length."""

    def __init__(self, app: ASGIApp) -> None:
        self.app = app

    async def __call__(self, scope: Scope, receive: Receive, send: Send) -> None:
        if scope["type"] != "http" or scope.get("method") not in ("POST", "PUT", "PATCH"):
            await self.app(scope, receive, send)
            return
        body = bytearray()
        while True:
            message = await receive()
            if message["type"] == "http.disconnect":
                return
            chunk = message.get("body", b"")
            if len(body) + len(chunk) > MAX_REQUEST_BYTES:
                await JSONResponse({"error": {"code": "too_large", "message": "Тело запроса превышает 8 МиБ"}},
                                   413)(scope, receive, send)
                return
            body.extend(chunk)
            if not message.get("more_body", False):
                break
        delivered = False

        async def replay() -> Message:
            nonlocal delivered
            if not delivered:
                delivered = True
                return {"type": "http.request", "body": bytes(body), "more_body": False}
            return await receive()

        await self.app(scope, replay, send)


def create_agent_app(runtime: Any, service: Any) -> FastAPI:
    """Приложение сервера агентов; отчёты обрабатываются в контексте runtime."""
    from protocol import __version__

    app = FastAPI(title="DNO Tool Agent API", docs_url=None, redoc_url=None, openapi_url=None)
    app.add_middleware(BodyLimitMiddleware)
    app.add_middleware(BindContextMiddleware, ctx=runtime.ctx)

    @app.exception_handler(CoreError)
    async def core_error(_request: Request, error: CoreError) -> JSONResponse:
        headers = {}
        retry = getattr(error, "retry_after", 0)
        if retry:
            headers["Retry-After"] = str(retry)
        return JSONResponse({"error": {"code": error.code, "message": error.message, **error.details()}},
                            error.status, headers=headers)

    @app.exception_handler(RequestValidationError)
    async def invalid(_request: Request, _error: RequestValidationError) -> JSONResponse:
        return JSONResponse({"error": {"code": "invalid", "message": "Неверный запрос"}}, 422)

    def peer(request: Request) -> str:
        return request.client.host if request.client else ""

    @app.get(f"{PREFIX}/hello")
    def hello() -> dict:
        return {"protocol": PROTOCOL_VERSION, "version": __version__}

    @app.post(f"{PREFIX}/enroll")
    def enroll(request: Request, body: dict) -> dict:
        return service.enroll(body, peer(request))

    @app.post(f"{PREFIX}/report")
    def report(request: Request, body: dict) -> dict:
        return service.report(request.headers.get("authorization", ""), body, peer(request))

    @app.get(f"{PREFIX}/jobs/{{job_id}}/package")
    def update_package(request: Request, job_id: str) -> dict:
        row = service.authenticate(request.headers.get("authorization", ""))
        return service.jobs.update_package(row, job_id)

    @app.post(f"{PREFIX}/jobs/{{job_id}}")
    def job_result(request: Request, job_id: str, body: dict) -> dict:
        row = service.authenticate(request.headers.get("authorization", ""))
        return service.jobs.receive(row, job_id, body)

    return app


class AgentServerManager:
    """Запуск и остановка сервера агентов (uvicorn в своём потоке, HTTPS с ключом сервера)."""

    def __init__(self, runtime: Any, service: Any, publish: Callable[[str, dict], Any]) -> None:
        self._runtime = runtime
        self._service = service
        self._publish = publish
        self._lock = threading.RLock()
        self._thread: threading.Thread | None = None
        self._server: Any = None
        self._started = False
        self._port = 0
        self._last_error = ""
        self._conflict: dict[str, Any] | None = None
        # Порты, которые нельзя предлагать (веб, ноды): задаёт ядро.
        self.avoid_ports: Callable[[], set[int]] = set
        self._stop_event = threading.Event()

    @property
    def is_running(self) -> bool:
        thread = self._thread
        return self._started and thread is not None and thread.is_alive()

    def status(self) -> dict[str, Any]:
        return {"running": self.is_running, "port": self._port if self.is_running else 0, "error": self._last_error,
                "conflict": self._conflict, "suggested_port": suggested_port(self._conflict, self.avoid_ports())}

    def _changed(self) -> None:
        self._publish(STATE_EVENT, self.status())

    def start(self, host: str = "0.0.0.0") -> bool:
        import uvicorn

        from core.nodes.transport import load_node_tls
        from core.web.uvicorn_server import (create_uvicorn_server, startup_failure_message, uvicorn_log_relay,
                                             wait_for_startup)

        with self._lock:
            if self.is_running:
                self._last_error = "Сервер агентов уже запущен."
                return False
            if self._thread is not None and self._thread.is_alive():
                self._last_error = "Предыдущий сервер агентов ещё завершается, повторите через несколько секунд."
                return False
            self._last_error = ""
            self._conflict = None
            self._stop_event.clear()
            bind_port = int(self._service.config().listen_port)
            try:
                app = create_agent_app(self._runtime, self._service)
            except Exception as error:  # noqa: BLE001
                log.exception("Сервер агентов: не удалось создать приложение")
                self._last_error = f"Не удалось создать приложение: {error}"
                return False
            cfg = uvicorn.Config(app, host=host, port=bind_port, log_level="warning", access_log=False, workers=1,
                                 timeout_graceful_shutdown=3, timeout_keep_alive=30, log_config=None)
            try:
                tls_context = load_node_tls(cfg, self._service.ensure_private_key())
                cfg.ssl.sni_callback = lambda connection, _name, _initial: setattr(connection, "context", tls_context)
            except Exception as error:  # noqa: BLE001
                self._last_error = f"Ошибка загрузки TLS: {type(error).__name__}"
                log.error("Сервер агентов: %s", self._last_error)
                self._changed()
                return False
            server = create_uvicorn_server(cfg)

            def run() -> None:
                try:
                    server.run()
                except Exception:  # noqa: BLE001
                    log.exception("Сервер агентов: ошибка в потоке сервера")
                finally:
                    was_running = self._started
                    self._started = False
                    if was_running:
                        self._changed()

            thread = CtxThread(target=run, name="dno-agents", daemon=True)
            relay = uvicorn_log_relay()
            relay.forget(thread.name)
            self._server, self._thread, self._started = server, thread, True
            thread.start()
            outcome = wait_for_startup(server, thread, self._stop_event)
            if outcome == "started":
                self._port = bind_port
                log.info("Сервер агентов запущен на порту %s", bind_port)
                self._changed()
                return True
            self._started = False
            server.should_exit = True
            detail = relay.take(thread.name)
            self._last_error = startup_failure_message(bind_port, outcome, detail)
            from core.net.port_owner import port_conflict

            text, self._conflict = port_conflict(bind_port, outcome, detail)
            if text:
                self._last_error = text
            log.error("Сервер агентов: %s", self._last_error)
            self._changed()
            return False

    def stop(self) -> bool:
        self._stop_event.set()
        with self._lock:
            server, thread, running = self._server, self._thread, self.is_running
            if server is not None:
                server.should_exit = True
            self._started = False
        if thread is not None and thread.is_alive():
            thread.join(timeout=5)
            if thread.is_alive():
                log.warning("Сервер агентов: поток не завершился за 5 секунд")
        if running:
            log.info("Сервер агентов остановлен")
            self._changed()
        return running

    def restart(self) -> bool:
        self.stop()
        return self.start()
