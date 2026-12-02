"""Веб-сервер управления: отдельный uvicorn в потоке ядра, на своём порту и со своим входом.

Запуск, остановка и перезапуск ждут секунды, поэтому вызываются из пула API, а не из
цикла событий ядра. Не успевший запуститься сервер останавливается, причина отказа
(занят порт, нет прав, ошибка HTTPS) возвращается в `last_error`. Смена состояния -
событие `web.state` {running, url, error}.
"""

from __future__ import annotations

import logging
import threading
from core.context import CtxThread
from dataclasses import replace
from typing import Any, Callable

from core.net.port_owner import suggested_port
from core.web.config import WebConfig, has_web_accounts
from core.web.urls import web_base_url

log = logging.getLogger(__name__)


class WebServerManager:
    def __init__(self, config: Callable[[], WebConfig], app_factory: Callable[[], Any],
                 publish: Callable[[str, dict], Any]) -> None:
        self._config = config
        self._app_factory = app_factory
        self._publish = publish
        self._lock = threading.RLock()
        self._thread: threading.Thread | None = None
        self._server: Any = None
        self._started = False
        self._stop_event = threading.Event()
        self._not_starting = threading.Event()
        self._not_starting.set()
        self._last_error = ""
        self._url = ""
        # Занятый порт: владелец (core.net.port_owner); свободный порт считается при показе.
        self._conflict: dict[str, Any] | None = None
        # Порты, которые нельзя предлагать (порт сервера ноды): задаёт ядро.
        self.avoid_ports: Callable[[], set[int]] = set
        self.on_stopped: Callable[[], None] | None = None

    @property
    def last_error(self) -> str:
        return self._last_error

    @property
    def is_running(self) -> bool:
        thread = self._thread
        return self._started and thread is not None and thread.is_alive()

    @property
    def is_starting(self) -> bool:
        return not self._not_starting.is_set()

    def status(self) -> dict[str, Any]:
        return {"running": self.is_running, "starting": self.is_starting, "url": self._url if self.is_running else "",
                "error": self._last_error, "conflict": self._conflict,
                "suggested_port": suggested_port(self._conflict, self.avoid_ports())}

    def _changed(self) -> None:
        self._publish("web.state", self.status())

    def start(self) -> bool:
        with self._lock:
            if self.is_starting:
                self._last_error = "Запуск сервера уже выполняется."
                return False
            if self.is_running:
                self._last_error = "Сервер уже запущен."
                return False
            if self._thread is not None and self._thread.is_alive():
                self._last_error = "Предыдущий сервер ещё завершается, повторите через несколько секунд."
                return False
            if not has_web_accounts(self._config()):
                self._last_error = "Нет пользователей веб-доступа и не включён вход через LDAP."
                self._changed()
                return False
            self._not_starting.clear()
            self._stop_event.clear()
            self._last_error = ""
            self._conflict = None
        self._changed()
        try:
            return self._start_server()
        finally:
            self._not_starting.set()
            self._changed()

    def _start_server(self) -> bool:
        import uvicorn

        from core.web.tls import WebTlsError, configure_uvicorn
        from core.web.uvicorn_server import (create_uvicorn_server, startup_failure_message, uvicorn_log_relay,
                                             wait_for_startup)

        web = self._config()
        bind_host = web.host or "0.0.0.0"
        bind_port = int(web.port or 8765)
        try:
            app = self._app_factory()
        except Exception as error:  # noqa: BLE001 - сервер без приложения на каждый запрос отвечал бы ошибкой
            log.exception("Веб-сервер: не удалось создать приложение")
            self._last_error = f"Не удалось создать приложение: {error}"
            return False
        if self._stop_event.is_set():
            self._close_app(app)
            return False
        cfg = uvicorn.Config(app, host=bind_host, port=bind_port, log_level="warning", access_log=False, workers=1,
                             timeout_graceful_shutdown=5, log_config=None)
        try:
            tls_enabled = configure_uvicorn(cfg, web)
        except WebTlsError as error:
            # Перехода на HTTP нет: пользователь рассчитывает на шифрование.
            self._last_error = f"HTTPS: {error}"
            log.error("Веб-сервер: %s", self._last_error)
            self._close_app(app)
            return False
        # С HTTPS адрес http:// на том же порту перенаправляется на https://.
        server = create_uvicorn_server(cfg, redirect_http=tls_enabled)

        def run() -> None:
            try:
                server.run()
            except Exception:  # noqa: BLE001 - поток сервера не должен падать молча
                log.exception("Веб-сервер: ошибка в потоке сервера")
            finally:
                with self._lock:
                    was_running = self._started
                    self._started = False
                if was_running:
                    self._changed()
                if self.on_stopped is not None:
                    self.on_stopped()

        thread = CtxThread(target=run, name="dno-web", daemon=True)
        relay = uvicorn_log_relay()
        relay.forget(thread.name)
        with self._lock:
            self._server = server
            self._thread = thread
            self._started = True
        thread.start()
        outcome = wait_for_startup(server, thread, self._stop_event)
        if outcome == "started":
            self._url = web_base_url(replace(web, port=bind_port), bind_host)
            log.info("Веб-сервер запущен: %s/", self._url)
            return True
        with self._lock:
            self._started = False
        if outcome != "exited":
            server.should_exit = True
        if outcome == "timeout":
            thread.join(timeout=5)
        detail = relay.take(thread.name)
        self._last_error = startup_failure_message(bind_port, outcome, detail)
        from core.net.port_owner import port_conflict

        text, self._conflict = port_conflict(bind_port, outcome, detail)
        if text:
            self._last_error = text
        log.log(logging.INFO if outcome == "stopped" else logging.ERROR, "Веб-сервер: %s", self._last_error)
        # Сервер не запустился: остановка из lifespan могла не наступить, пулы приложения
        # иначе остались бы в мониторе до перезапуска ядра (и удваивались при каждой попытке).
        self._close_app(app)
        return False

    @staticmethod
    def _close_app(app: Any) -> None:
        close = getattr(getattr(app, "state", None), "close", None)
        if callable(close):
            close()

    def stop(self) -> bool:
        self._stop_event.set()
        self._not_starting.wait(timeout=5)
        with self._lock:
            server, thread, running = self._server, self._thread, self.is_running
            if server is not None and (running or (thread is not None and thread.is_alive())):
                server.should_exit = True
            self._started = False
        if thread is not None and thread.is_alive():
            thread.join(timeout=5)
            if thread.is_alive():
                log.warning("Веб-сервер: поток не завершился за 5 секунд")
        self._changed()
        if running:
            log.info("Веб-сервер остановлен")
        return running

    def restart(self) -> bool:
        self.stop()
        return self.start()
