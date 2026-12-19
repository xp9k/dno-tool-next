"""Маршруты API веб-интерфейса поверх служб ядра (хосты, задания, Veyon, миниатюры и т. д.).

Хост в браузере определяется только по iid: сетевой адрес, порт и учётные данные
браузеру не передаются. Изменяющие запросы требуют сессию и заголовок
`X-Dno-Request` (см. auth.py), WebSocket - cookie сессии и свой Origin.
"""

from __future__ import annotations

import asyncio
import base64
import json
import logging
import random
import socket
import threading
import time
import uuid
from pathlib import Path
from typing import Any, Callable

from fastapi import Depends, FastAPI, HTTPException, Request, WebSocket, WebSocketDisconnect
from fastapi.responses import JSONResponse, Response, StreamingResponse
from starlette.concurrency import run_in_threadpool

from core.commands.device import Device
from core.errors import NotFound
from core.services.pools import TrackedThreadPoolExecutor
from core.thumbnails.config import ABSOLUTE_MAX_THUMBNAIL_DIMENSION, thumbnail_dimensions
from core.thumbnails.types import ThumbnailResult, ThumbnailStatus
from core.web import assets
from core.web.auth import COOKIE_NAME, Session, is_secure_transport, origin_allowed
from core.web.terminal import TerminalManager
from core.web.jobs import FINISHED_STATES, WebJobManager
from core.web.uploads import MAX_UPLOAD_BYTES, TaskUploadStore

log = logging.getLogger(__name__)

THUMBNAIL_CONSUMER = "web"
# Как часто поток живых статусов проверяет сессию и ревизию дерева хостов, с.
LIVE_CHECK_SEC = 5.0
VEYON_ICON_FEATURES = ("lock", "unlock", "powerdown", "reboot", "logoff", "lock_input", "unlock_input", "login",
                       "website", "start_app", "message", "power_on", "restart_service")
DESKTOP_ICONS = (
    "menu_hosts", "menu_scanner", "menu_ping", "camera", "menu_monitoring", "agent_jobs", "menu_info", "menu_terminal",
    "menu_sftp", "folder", "menu_import", "menu_export", "menu_delete", "menu_camera_view", "menu_camera_record",
    "menu_camera_stop", "menu_abort", "command_ssh", "command_local", "command_sftp", "command_background",
    "command_desktop_session", "menu_refresh", "menu_up", "menu_add_folder", "menu_upload", "menu_download",
    "menu_rename", "menu_save", "camera_view_list", "camera_view_1", "camera_view_4", "camera_view_6",
    "camera_view_6_focus", "camera_view_9", "camera_view_16", "scan_ping", "scan_analyze", "online", "offline",
    "default",
)
# Поля хоста, которые получает браузер (только отображение и выбор).
HOST_PUBLIC_FIELDS = ("iid", "name", "host")


# --- Деревья хостов и задач ---------------------------------------------------------

def _is_host_leaf(node: Any) -> bool:
    return isinstance(node, dict) and "host" in node and "name" in node


def _is_task_leaf(node: Any) -> bool:
    return isinstance(node, dict) and "commands" in node and "name" in node


def _normalize_tree(node: Any, is_leaf: Callable[[Any], bool], leaf: Callable[[dict], Any]) -> Any:
    """Папка с пустым или не-списком значением - пустой список, одиночный лист оборачивается в список."""
    if is_leaf(node):
        return leaf(node)
    if isinstance(node, dict):
        out: dict[str, Any] = {}
        for key, value in node.items():
            if isinstance(value, list):
                out[key] = [_normalize_tree(child, is_leaf, leaf) for child in value]
            elif is_leaf(value):
                out[key] = [leaf(value)]
            else:
                out[key] = []
        return out
    return node


def _public_host(host: dict) -> dict:
    return {k: v for k, v in host.items() if k in HOST_PUBLIC_FIELDS}


def normalize_hosts(data: Any) -> list[Any]:
    if not isinstance(data, list):
        return []
    return [_normalize_tree(item, _is_host_leaf, _public_host) for item in data]


def normalize_commands(data: Any) -> list[Any]:
    if not isinstance(data, list):
        return []
    return [_normalize_tree(item, _is_task_leaf, lambda task: task) for item in data]


def missing_task_params(task: dict[str, Any], params: dict[str, Any], uploads: Any) -> list[str]:
    """Подписи параметров задачи без значения; пустая строка и пробелы значением не считаются."""
    tokens = uploads if isinstance(uploads, dict) else {}
    missing = []
    for index, label in enumerate(task.get("params") or [], 1):
        key = f"param{index}"
        text = str(label)
        if text.startswith("file:"):
            if not tokens.get(key):
                missing.append(text[5:].strip() or "Файл")
        elif not str(params.get(key) or "").strip():
            missing.append(text)
    return missing


def register_routes(app: FastAPI, runtime: Any, current_session: Callable) -> None:
    """Подключить маршруты браузера; каждый требует сессию (`current_session`)."""
    from core.web.config import load_web_config

    def web_config():
        return load_web_config(runtime.settings_store)

    jobs = WebJobManager(runtime._execution_threads, lambda: web_config().job_ttl_minutes)
    uploads = TaskUploadStore()
    # Подключения экрана (рукопожатие Veyon ждёт подтверждения на хосте до минуты)
    # идут в своём пуле на web.rfb_thread_count потоков, лишние ждут в очереди.
    rfb_pools: dict[str, Any] = {"pool": None, "size": 0}
    rfb_lock = threading.Lock()

    def rfb_executor() -> TrackedThreadPoolExecutor:
        """Пул на web.rfb_thread_count потоков; новый лимит - новый пул, начатое дорабатывает."""
        size = max(1, int(web_config().rfb_thread_count or 1))
        with rfb_lock:
            if rfb_pools["pool"] is None or rfb_pools["size"] != size:
                old = rfb_pools["pool"]
                rfb_pools["pool"] = TrackedThreadPoolExecutor(max_workers=size, thread_name_prefix="web-rfb",
                                                              label="RFB-мост веб-сервера", source="web")
                rfb_pools["size"] = size
                if old is not None:
                    old.shutdown(wait=False)
            return rfb_pools["pool"]
    background: list[asyncio.Task] = []
    veyon_stats: dict[str, Any] = {"at": -float("inf"), "value": {}}
    thumb_pool: dict[str, Any] = {"pool": None, "size": 0}
    thumb_lock = threading.Lock()
    app.state.jobs = jobs
    terminal_manager = TerminalManager(lambda iid: runtime.store.get(iid))
    app.state.terminal_manager = terminal_manager

    def runtime_thumbnails():
        return getattr(runtime, "thumbnails", None)

    async def on_startup() -> None:
        jobs.set_loop(asyncio.get_running_loop())

        async def housekeeping() -> None:
            # Завершённые задания и брошенные загрузки удаляются по сроку, даже если
            # страницу никто не открывает.
            while True:
                await asyncio.sleep(60)
                try:
                    await asyncio.to_thread(jobs.cleanup_expired)
                    await asyncio.to_thread(uploads.sweep)
                except Exception:  # noqa: BLE001 - очистка повторится через минуту
                    log.warning("Веб: ошибка очистки заданий и загрузок", exc_info=True)

        background.append(asyncio.create_task(housekeeping()))

    def on_shutdown() -> None:
        for task in background:
            task.cancel()
        jobs.shutdown()
        uploads.close()
        terminal_manager.stop()
        with rfb_lock:
            pool, rfb_pools["pool"] = rfb_pools["pool"], None
        if pool is not None:
            pool.shutdown(wait=False, cancel_futures=True)
        with thumb_lock:
            pool, thumb_pool["pool"] = thumb_pool["pool"], None
        if pool is not None:
            pool.shutdown(wait=False, cancel_futures=True)
        service = runtime_thumbnails()
        if service is not None:
            service.release_consumer(THUMBNAIL_CONSUMER)

    app.state.on_startup.append(on_startup)
    app.state.on_shutdown.append(on_shutdown)

    def thumbnail_executor() -> TrackedThreadPoolExecutor:
        service = runtime_thumbnails()
        size = max(1, int(service.config.thread_count if service is not None else 8))
        with thumb_lock:
            if thumb_pool["pool"] is None or thumb_pool["size"] != size:
                old = thumb_pool["pool"]
                thumb_pool["pool"] = TrackedThreadPoolExecutor(max_workers=size, thread_name_prefix="web-thumbnail",
                                                               label="Миниатюры веб-сервера", source="web")
                thumb_pool["size"] = size
                if old is not None:
                    old.shutdown(wait=False)
            return thumb_pool["pool"]

    def submit_capture(fn: Callable[[], Any], metadata: dict[str, Any]) -> Any:
        """Захват миниатюры в пуле планировщика ядра: лимит thumbnails.thread_count общий с клиентом."""
        scheduler = getattr(runtime, "thumbnail_scheduler", None)
        if scheduler is not None:
            return scheduler.submit(fn, metadata=metadata)
        return thumbnail_executor().submit(fn, metadata=metadata)

    def theme() -> str:
        return assets.current_theme(runtime.settings_store.document())

    def resolve(iid: str) -> dict[str, Any]:
        if not isinstance(iid, str) or not iid:
            raise HTTPException(400, "Не указан iid устройства")
        try:
            return runtime.store.get(iid)
        except NotFound:
            raise HTTPException(404, "Устройство не найдено") from None

    def viewer_or_session(request: Request, iid: str = "") -> Session | None:
        return app.state.viewer_or_session(request, iid)

    def viewer_post(request: Request, iid: Any) -> None:
        """Изменяющий запрос страницы экрана: токен vt этого хоста или сессия с заголовком страницы."""
        if request.query_params.get("vt"):
            if not app.state.viewer_token_valid(request, iid if isinstance(iid, str) else ""):
                raise HTTPException(401, "Ссылка на экран устарела")
            return
        current_session(request)

    def check_port(host: dict[str, Any]) -> int:
        port = host.get("port")
        return port if type(port) is int and 1 <= port <= 65535 else int(runtime.settings.ssh_port or 22)

    async def probe_tcp(address: str, port: int, timeout: float, check: str, name: str) -> bool:
        """Проверка порта общим пробером ядра, без занятого на весь таймаут потока."""
        future = runtime._prober.probe(address, port, timeout,
                                       metadata={"type": "web_status", "check": check, "host": address,
                                                 "device": name or address, "source": "web"})
        return bool(await asyncio.wrap_future(future))

    async def host_online(host: dict[str, Any], check: str, timeout: float = 1.0) -> bool:
        return await probe_tcp(str(host.get("host") or ""), check_port(host), timeout, check,
                               str(host.get("name") or ""))

    def svg_response(name: str) -> Response:
        data = assets.icon_bytes(name, theme())
        if data is None:
            raise HTTPException(404, f"Иконка {name} недоступна")
        return Response(content=data, media_type="image/svg+xml", headers={"Cache-Control": "no-store"})

    # --- Сведения о сервере и иконки ------------------------------------------------

    @app.get("/api/version")
    def version(_session: Session = Depends(current_session)) -> dict:
        from protocol import __version__

        return {"version": __version__, "product": "dno-tool",
                "thread_count": max(1, int(runtime.settings.thread_count or 1)),
                "command_thread_count": max(1, runtime._execution_threads()),
                "job_ttl_minutes": web_config().job_ttl_minutes, "multi_user": True}

    @app.get("/api/tools/icons")
    def desktop_icons(_session: Session = Depends(current_session)) -> dict:
        from core.scanner.device_classifier import TYPE_ICON_KEYS

        current = theme()
        icons = {}
        for name in dict.fromkeys(list(DESKTOP_ICONS) + sorted(set(TYPE_ICON_KEYS.values()))):
            text = assets.icon_text(name + ".svg", current)
            if text is not None:
                icons[name] = text
        return icons

    @app.get("/api/icon-set")
    def icon_set(_session: Session = Depends(current_session)) -> JSONResponse:
        current = theme()
        out: dict[str, Any] = {s: assets.icon_text(f"{s}.svg", current)
                               for s in ("online", "offline", "default", "veyon_down")}
        service = runtime_thumbnails()
        out["thumbnail"] = assets.thumbnail_theme(current, service.config.style if service else "monitor")
        return JSONResponse(out, headers={"Cache-Control": "no-store"})

    @app.get("/api/veyon/icon-set")
    def veyon_icon_set(_session: Session = Depends(current_session)) -> JSONResponse:
        current = theme()
        out: dict[str, Any] = {f: assets.icon_text(f"veyon_{f}.svg", current) for f in VEYON_ICON_FEATURES}
        out["veyon"] = assets.icon_text("menu_veyon.svg", current)
        out["control"] = assets.icon_text("menu_veyon_control.svg", current)
        return JSONResponse(out, headers={"Cache-Control": "no-store"})

    @app.get("/api/icon/{iid}")
    async def device_icon(iid: str, s: str | None = None, _session: Session = Depends(current_session)) -> Response:
        if s in ("online", "offline", "default", "veyon_down"):
            return svg_response(f"{s}.svg")
        host = resolve(iid)
        online = await host_online(host, "icon", 1.5)
        return svg_response("online.svg" if online else "offline.svg")

    # --- Хосты, задачи и выбор сессии ----------------------------------------------

    @app.get("/api/hosts")
    def get_hosts(_session: Session = Depends(current_session)) -> list:
        return normalize_hosts(runtime.store.export_file_data())

    @app.get("/api/commands")
    def get_commands(_session: Session = Depends(current_session)) -> list:
        return normalize_commands(runtime.commands.snapshot()["tasks"])

    @app.get("/api/session/hosts")
    def get_session_hosts(session: Session = Depends(current_session)) -> dict:
        return {"hosts": list(session.selected_hosts)}

    @app.post("/api/session/hosts")
    def set_session_hosts(payload: dict, session: Session = Depends(current_session)) -> dict:
        hosts = payload.get("hosts", []) if isinstance(payload, dict) else None
        if not isinstance(hosts, list):
            raise HTTPException(400, "Ожидается {hosts: [...]}")
        session.selected_hosts = [h for h in hosts if isinstance(h, str)][:65536]
        return {"success": True}

    # --- Статусы и миниатюры ----------------------------------------------------------

    def max_dimension() -> int:
        service = runtime_thumbnails()
        if service is None:
            return 2048
        return min(service.config.resources.max_thumbnail_dimension, ABSOLUTE_MAX_THUMBNAIL_DIMENSION)

    def default_dimensions() -> tuple[int, int]:
        service = runtime_thumbnails()
        if service is None:
            return 256, 144
        return thumbnail_dimensions(service.config, service.config.width)

    def checked_dimensions(width: Any, height: Any) -> tuple[int, int]:
        maximum = max_dimension()
        if type(width) is not int or type(height) is not int or not (1 <= width <= maximum and 1 <= height <= maximum):
            raise HTTPException(400, f"Размер миниатюры должен быть от 1 до {maximum} пикселей")
        return width, height

    def thumbnail_event(iid: str, online: bool, result: ThumbnailResult | None = None) -> dict[str, Any]:
        out = {
            "iid": iid, "online": bool(online),
            "thumbnail": base64.b64encode(result.data).decode("ascii") if result and result.data else None,
            "mime": result.mime if result and result.data else None,
            "backend": result.backend if result else None,
            "backend_ok": result.backend_ok if result else None,
            "thumbnail_status": str(result.status) if result else None,
        }
        if (online and result and result.backend == "veyon" and result.status == ThumbnailStatus.UNAVAILABLE
                and result.error_code == "veyon_server_port_closed"):
            out["veyon"] = False
        return out

    @app.get("/api/veyon/status")
    async def veyon_status(_session: Session = Depends(current_session)) -> dict:
        def read_status() -> tuple[bool, dict[str, Any]]:
            from core.services.monitor import webapi_server_stats

            installed_ = runtime.veyon.is_available()
            # Память службы и соединения WebAPI (диагностика утечки соединений), не чаще раза в 5 с.
            now = time.monotonic()
            if installed_ and runtime.veyon.settings.transport != "native" and now - veyon_stats["at"] >= 5:
                try:
                    url = str(runtime.settings_store.veyon_settings().get("webapi_url") or "")
                    veyon_stats["value"] = webapi_server_stats(url)
                except Exception:  # noqa: BLE001 - диагностика необязательна
                    veyon_stats["value"] = {}
                veyon_stats["at"] = now
            return installed_, dict(veyon_stats["value"]) if installed_ else {}

        installed, stats = await run_in_threadpool(read_status)
        veyon_section = runtime.settings_store.document().get("veyon")
        bridge_enabled = not (isinstance(veyon_section, dict) and veyon_section.get("rfb_bridge_enabled", True) is False)
        service = runtime_thumbnails()
        config = service.config if service else None
        vnc = runtime.settings_store.vnc()
        return {
            "available": installed,
            "thumbnails_available": bool(service and service.is_available(runtime.store.hosts())),
            "features_available": installed,
            "power_features_available": True,
            "thumbnail_interval_sec": config.interval_sec if config else 5,
            "thumbnail_width": config.width if config else None,
            "thumbnail_scale": config.scale if config else 1,
            "thumbnail_max_dimension": max_dimension(),
            "thumbnail_backend": config.backend if config else "veyon",
            "thumbnail_backends": ["veyon", "vnc"],
            "rfb_bridge_available": installed and bridge_enabled,
            "server_port": runtime.veyon.endpoint().server_port if installed else 0,
            "vnc_port": vnc["vnc_port"],
            "vnc_enabled": True,
            "service_pid": stats.get("pid"), "service_rss_mb": stats.get("rss_mb"),
            "service_commit_mb": stats.get("commit_mb"), "webapi_established": stats.get("webapi_established"),
            "webapi_close_wait": stats.get("webapi_close_wait"),
        }

    @app.post("/api/hosts/probe")
    async def hosts_probe(payload: dict, _session: Session = Depends(current_session)) -> Response:
        """Поток SSE: по событию на хост (статус и, по запросу, миниатюра) по мере готовности."""
        iids = payload.get("iids", []) if isinstance(payload, dict) else None
        if not isinstance(iids, list):
            raise HTTPException(400, "Ожидается {iids: [...]}")
        iids = list(dict.fromkeys(i for i in iids if isinstance(i, str)))[:4096]
        if not iids:
            return JSONResponse({})
        want_thumb = bool(payload.get("thumbnail", False))
        dw, dh = default_dimensions()
        width, height = checked_dimensions(payload.get("width", dw), payload.get("height", dh))
        service = runtime_thumbnails()
        cancelled = threading.Event()
        stagger = float(service.config.stagger_sec) if service else 0.0

        def capture(host: dict[str, Any], online: bool) -> ThumbnailResult:
            if cancelled.is_set():
                return ThumbnailResult(backend=service.effective_backend(host), status=ThumbnailStatus.CANCELLED)
            return service.get_thumbnail(host, width, height, online=online, consumer=THUMBNAIL_CONSUMER)

        async def probe_one(iid: str) -> dict[str, Any]:
            try:
                host = runtime.store.get(iid)
            except NotFound:
                return thumbnail_event(iid, False)
            if stagger > 0:
                # Разброс: статусы и миниатюры появляются постепенно, пул работает ровно.
                await asyncio.sleep(random.uniform(0, stagger))
            if cancelled.is_set():
                return thumbnail_event(iid, False)
            online = await host_online(host, "probe")
            if not want_thumb or service is None:
                return thumbnail_event(iid, online)
            future = submit_capture(lambda: capture(host, online),
                                    {"type": "web_thumbnail", "host": host.get("host"), "device": host.get("name"),
                                     "source": "web"})
            return thumbnail_event(iid, online, await asyncio.wrap_future(future))

        tasks = [asyncio.ensure_future(probe_one(iid)) for iid in iids]

        async def stream():
            try:
                for next_done in asyncio.as_completed(tasks):
                    yield f"data: {json.dumps(await next_done)}\n\n"
                yield "event: done\ndata: {}\n\n"
            finally:
                cancelled.set()
                for task in tasks:
                    if not task.done():
                        task.cancel()

        return StreamingResponse(stream(), media_type="text/event-stream",
                                 headers={"Cache-Control": "no-store", "X-Accel-Buffering": "no"})

    @app.get("/api/thumbnail/{iid}")
    async def thumbnail(iid: str, request: Request, _session: Session = Depends(current_session)) -> Response:
        dw, dh = default_dimensions()
        try:
            width = int(request.query_params.get("width", dw))
            height = int(request.query_params.get("height", dh))
        except ValueError:
            raise HTTPException(400, f"Размер миниатюры должен быть от 1 до {max_dimension()} пикселей") from None
        width, height = checked_dimensions(width, height)
        host = resolve(iid)
        online = await host_online(host, "thumbnail")
        service = runtime_thumbnails()
        headers = {"Cache-Control": "no-store", "X-Host-Online": str(bool(online)).lower()}
        if service is None:
            response = svg_response("online.svg" if online else "offline.svg")
            response.headers.update(headers)
            return response
        future = submit_capture(
            lambda: service.get_thumbnail(host, width, height, online=online, consumer=THUMBNAIL_CONSUMER),
            {"type": "web_thumbnail", "host": host.get("host"), "device": host.get("name"), "source": "web"})
        result: ThumbnailResult = await asyncio.wrap_future(future)
        headers.update({"X-Thumbnail-Backend": result.backend, "X-Thumbnail-Status": str(result.status)})
        if result.data and result.status == ThumbnailStatus.OK:
            return Response(content=result.data, media_type=result.mime or "image/png", headers=headers)
        icon = "offline.svg" if not online else "veyon_down.svg" if result.backend_ok is False else "online.svg"
        response = svg_response(icon)
        response.headers.update(headers)
        return response

    # --- Сведения о хосте (подсказка) ---------------------------------------------

    @app.get("/api/host_info/{iid}")
    async def host_info(iid: str, _session: Session = Depends(current_session)) -> dict:
        from core.web.host_info import collect_host_info

        return await collect_host_info(runtime, resolve(iid), source="web")

    # --- Доступность серверов экрана (кнопки карточки) --------------------------------

    def vnc_port_of(host: dict[str, Any]) -> int:
        port = host.get("vnc_port")
        return port if type(port) is int and 1 <= port <= 65535 else int(runtime.settings_store.vnc()["vnc_port"])

    async def vnc_probe(iid: str, check: str) -> dict:
        host = resolve(iid)
        port = vnc_port_of(host)
        ok = await probe_tcp(str(host.get("host") or ""), port, 2.0, check, str(host.get("name") or ""))
        return {"available": ok, "port": port}

    @app.get("/api/vnc/available")
    async def vnc_available(iid: str, _viewer: Session | None = Depends(viewer_or_session)) -> dict:
        return await vnc_probe(iid, "vnc_available")

    @app.get("/api/krfb/available")
    async def krfb_available(iid: str, _viewer: Session | None = Depends(viewer_or_session)) -> dict:
        return await vnc_probe(iid, "krfb_available")

    @app.get("/api/veyon/available")
    async def veyon_available(iid: str, _viewer: Session | None = Depends(viewer_or_session)) -> dict:
        host = resolve(iid)
        port = int(runtime.veyon.endpoint().server_port)
        address, name = str(host.get("host") or ""), str(host.get("name") or "")
        ok = await probe_tcp(address, port, 2.0, "veyon_available", name)
        if not ok:
            # Служба Veyon стартует позже SSH: одна повторная проверка через секунду.
            await asyncio.sleep(1.0)
            ok = await probe_tcp(address, port, 2.0, "veyon_available", name)
        return {"available": ok, "port": port}

    @app.get("/api/vnc/password")
    def vnc_password(iid: str = "", _viewer: Session | None = Depends(viewer_or_session)) -> dict:
        return {"password": runtime.settings_store.vnc()["vnc_password"] or ""}

    @app.get("/api/krfb/password")
    def krfb_password(iid: str = "", _viewer: Session | None = Depends(viewer_or_session)) -> dict:
        return {"password": runtime.settings_store.vnc()["vnc_password"] or ""}

    # --- Функции Veyon и управления, питание -------------------------------------------

    @app.post("/api/veyon/feature")
    async def veyon_feature(payload: dict, request: Request) -> dict:
        iid = payload.get("iid") if isinstance(payload, dict) else None
        viewer_post(request, iid)
        feature = payload.get("feature") if isinstance(payload, dict) else None
        if not iid or not isinstance(feature, str) or not feature:
            raise HTTPException(400, "Требуются поля 'iid' и 'feature'")
        arguments = payload.get("arguments") or {}
        if not isinstance(arguments, dict):
            raise HTTPException(400, "arguments - объект")
        names = runtime.features.names()
        if feature not in names:
            raise HTTPException(400, f"Неизвестная функция: {feature}. Доступные: {names}")
        host = resolve(iid)
        args = {key: value for key, value in arguments.items() if isinstance(value, str)}
        if feature == "start_app" and "cmd" in args:
            args["command"] = args.pop("cmd")
        if feature == "power_on" and not (args.get("mac") or host.get("mac_address")):
            raise HTTPException(400, "MAC-адрес не задан для устройства. Укажите mac_address в arguments.")
        try:
            outcome = await run_in_threadpool(runtime.features.call, feature, host, args)
        except Exception as error:  # noqa: BLE001 - причина уходит браузеру
            if getattr(error, "status", None) == 422:
                raise HTTPException(400, str(getattr(error, "message", error))) from None
            log.warning("Веб: функция %s на %s: %s", feature, host.get("host"), error)
            raise HTTPException(500, f"Ошибка выполнения: {error}") from None
        return {"success": bool(outcome.ok), "error": "" if outcome.ok else outcome.error, "feature": feature,
                "iid": iid}

    @app.post("/api/host/power")
    async def host_power(payload: dict, request: Request) -> dict:
        iid = payload.get("iid") if isinstance(payload, dict) else None
        viewer_post(request, iid)
        action = payload.get("action") if isinstance(payload, dict) else None
        if not iid or action not in ("reboot", "powerdown", "logoff"):
            raise HTTPException(400, "Требуются поля 'iid' и 'action' (reboot|powerdown|logoff)")
        device = Device.from_host(resolve(iid))
        control = runtime.host_control
        metadata = {"type": "web_power", "action": action, "host": device.host, "device": device.name or device.host,
                    "source": "web"}
        if action == "logoff":
            output, ok = await asyncio.wrap_future(jobs.submit_command(control.logoff_output, device, metadata=metadata))
            if not ok:
                raise HTTPException(500, f"Команда не выполнена: {output or 'нет вывода'}")
            return {"success": True, "action": action, "iid": iid, "output": output}
        # Хост гасит SSH сам: успех - команда принята, обрыв после отправки не ошибка.
        outcome = await asyncio.wrap_future(
            jobs.submit_command(control.send_power_command, device, action, metadata=metadata))
        if not outcome.ok:
            raise HTTPException(500, outcome.error or "Команда не отправлена")
        return {"success": True, "action": action, "iid": iid, "output": ""}

    # --- Задания -----------------------------------------------------------------

    @app.get("/api/jobs/active")
    def jobs_active(session: Session = Depends(current_session)) -> dict:
        return {"jobs": [job.describe() for job in jobs.list_active(session.owner)]}

    @app.get("/api/jobs/recent")
    def jobs_recent(session: Session = Depends(current_session)) -> dict:
        return {"jobs": [job.describe() for job in jobs.list_finished(session.owner)]}

    def own_job(job_id: str, session: Session):
        job = jobs.get(job_id)
        if job is None:
            raise HTTPException(404, "Задание не найдено")
        if job.owner != session.owner:
            raise HTTPException(403, "Доступ запрещён")
        return job

    @app.get("/api/jobs/{job_id}/events")
    async def job_events(job_id: str, since: int = 0, compact: bool = False,
                         session: Session = Depends(current_session)) -> Response:
        own_job(job_id, session)
        body = await asyncio.to_thread(jobs.encode_events, job_id, int(since), compact=compact)
        if body is None:
            raise HTTPException(404, "Задание не найдено")
        return Response(content=body, media_type="application/json")

    @app.post("/api/jobs/{job_id}/abort")
    def job_abort(job_id: str, session: Session = Depends(current_session)) -> dict:
        own_job(job_id, session)
        return {"success": jobs.abort(job_id)}

    @app.post("/api/task-uploads")
    async def upload_task_file(request: Request, task_iid: str, key: str, filename: str,
                               session: Session = Depends(current_session)) -> dict:
        """Принять поток файла во временный каталог, не раскрывая путь браузеру."""
        task = runtime.commands.find(task_iid)
        labels = task.get("params", []) if task else []
        allowed = {f"param{i + 1}" for i, label in enumerate(labels) if str(label).startswith("file:")}
        if key not in allowed:
            raise HTTPException(400, "Файловый параметр задачи не найден")
        length = request.headers.get("content-length", "")
        if length.isdigit() and int(length) > MAX_UPLOAD_BYTES:
            raise HTTPException(413, "Максимальный размер файла - 256 МиБ")
        token = None
        try:
            token = await asyncio.to_thread(uploads.begin, session.owner, task_iid, key, filename)
            async for chunk in request.stream():
                if chunk:
                    await asyncio.to_thread(uploads.write, token, chunk)
            uploads.complete(token)
            return {"upload_id": token}
        except ValueError as error:
            raise HTTPException(400, str(error)) from error
        except OSError as error:
            raise HTTPException(507, "Не удалось записать файл во временный каталог сервера") from error
        finally:
            # Неполный поток не должен оставаться доступным для запуска.
            if token is not None and not uploads.is_ready(token):
                await asyncio.to_thread(uploads.discard, token)

    @app.delete("/api/task-uploads/{token}")
    async def delete_task_file(token: str, session: Session = Depends(current_session)) -> dict:
        await asyncio.to_thread(uploads.discard, token, session.owner)
        return {"success": True}

    @app.post("/api/tools/command-highlight")
    async def command_highlight(payload: dict, _session: Session = Depends(current_session)) -> dict:
        """Подсветить текст команд для окна сведений о задаче, не исполняя его."""
        from core.text.command_highlight import highlight_commands

        commands = payload.get("commands") if isinstance(payload, dict) else None
        if not isinstance(commands, list) or len(commands) > 64:
            raise HTTPException(422, "commands - список до 64 шагов")
        items = []
        total = 0
        for item in commands:
            if not isinstance(item, dict) or set(item) - {"text", "type"} or not isinstance(item.get("text"), str):
                raise HTTPException(422, "Шаг - {text, type}")
            kind = item.get("type", "ssh")
            if kind not in ("ssh", "local") or len(item["text"]) > 131072:
                raise HTTPException(422, "Тип шага - ssh или local, текст до 128 КиБ")
            total += len(item["text"].encode("utf-8"))
            items.append({"text": item["text"], "type": kind})
        if total > 524288:
            raise HTTPException(422, "Слишком большой пакет для подсветки")
        return {"commands": await run_in_threadpool(highlight_commands, items)}

    # --- Живые статусы ------------------------------------------------------------
    #
    # Страница подписывает выбранные хосты, а статусы берутся у службы проверок ядра (те же, что
    # видит программа): изменения приходят сразу, без опроса по таймеру и без своего TCP-зонда.

    live_lock = threading.Lock()
    live_clients: set[LiveClient] = set()

    def status_changed(iid: str, online: bool | None) -> None:
        """Смена статуса в потоке проверок: только постановка в цикл событий страницы."""
        with live_lock:
            targets = [client for client in live_clients if iid in client.wanted]
        for client in targets:
            try:
                client.loop.call_soon_threadsafe(client.offer, iid, online)
            except RuntimeError:
                pass  # цикл сервера уже закрыт

    def status_service():
        return getattr(runtime, "status", None)

    def live_startup() -> None:
        if status_service() is not None:
            status_service().add_listener(status_changed)

    def live_shutdown() -> None:
        if status_service() is not None:
            status_service().remove_listener(status_changed)

    app.state.on_startup.append(live_startup)
    app.state.on_shutdown.append(live_shutdown)

    def known_statuses(iids: set[str]) -> dict[str, bool]:
        snapshot = status_service().snapshot() if status_service() is not None else []
        return {entry["iid"]: bool(entry["online"]) for entry in snapshot
                if entry["iid"] in iids and entry.get("online") is not None}

    @app.websocket("/ws/live")
    async def ws_live(ws: WebSocket) -> None:
        """Статусы подписанных хостов и признак изменения дерева хостов.

        Сообщения страницы: {"type": "status", "iids": [...]} - заменить набор хостов,
        {"type": "ping"}. Ответы: {"type": "status", "items": [{iid, online}], "full": bool}
        (full - полный снимок набора), {"type": "hosts"} - дерево изменилось, {"type": "pong"}.
        """
        token = ws.cookies.get(COOKIE_NAME)
        session = app.state.sessions.resolve(token)
        # Закрытие до accept браузер видит как 1006: страница не отличила бы выход от обрыва.
        await ws.accept()
        if session is None or not origin_allowed(ws.headers, app.state.public_url()):
            await ws.close(code=4401)
            return
        client = LiveClient(asyncio.get_running_loop())
        client_id = "web:" + uuid.uuid4().hex
        runtime.client_stream_opened(client_id)
        with live_lock:
            live_clients.add(client)
        send_lock = asyncio.Lock()

        async def send(message: dict[str, Any]) -> None:
            async with send_lock:
                await ws.send_text(json.dumps(message, ensure_ascii=False))

        async def subscribe(raw: Any) -> None:
            known = {h.get("iid") for h in runtime.store.hosts()}
            iids = list(dict.fromkeys(i for i in raw if isinstance(i, str) and i in known))[:4096] \
                if isinstance(raw, list) else []
            client.wanted = frozenset(iids)
            client.pending.clear()
            await run_in_threadpool(runtime.set_status_subscription, client_id, iids)
            statuses = known_statuses(client.wanted)
            unknown = [iid for iid in iids if iid not in statuses]
            if unknown and status_service() is not None:
                # Новые хосты проверяются сразу, а не через случайную начальную задержку.
                status_service().check_now(unknown)
            await send({"type": "status", "full": True,
                        "items": [{"iid": iid, "online": online} for iid, online in statuses.items()]})

        async def receive() -> None:
            while True:
                try:
                    message = json.loads(await ws.receive_text())
                except ValueError:
                    continue
                if not isinstance(message, dict):
                    continue
                if message.get("type") == "status":
                    await subscribe(message.get("iids"))
                elif message.get("type") == "ping":
                    await send({"type": "pong"})

        async def push() -> None:
            revision = runtime.store.revision
            while True:
                try:
                    await asyncio.wait_for(client.wake.wait(), LIVE_CHECK_SEC)
                except TimeoutError:
                    pass
                client.wake.clear()
                # Выход, смена пароля или удаление пользователя закрывают поток.
                if app.state.sessions.resolve(token) is None:
                    await ws.close(code=4401)
                    return
                if runtime.store.revision != revision:
                    revision = runtime.store.revision
                    await send({"type": "hosts"})
                if client.pending:
                    items = [{"iid": iid, "online": online} for iid, online in client.pending.items()
                             if iid in client.wanted]
                    client.pending.clear()
                    if items:
                        await send({"type": "status", "full": False, "items": items})

        tasks = [asyncio.create_task(receive()), asyncio.create_task(push())]
        try:
            await asyncio.wait(tasks, return_when=asyncio.FIRST_COMPLETED)
        except (WebSocketDisconnect, RuntimeError):
            pass
        finally:
            for task in tasks:
                task.cancel()
            await asyncio.gather(*tasks, return_exceptions=True)
            with live_lock:
                live_clients.discard(client)
            await run_in_threadpool(runtime.client_stream_closed, client_id)

    # --- Терминал -------------------------------------------------------------

    @app.websocket("/ws/terminal/{iid}")
    async def terminal_ws(ws: WebSocket, iid: str) -> None:
        """Интерактивная оболочка хоста: бинари ввода-вывода в WebSocket (xterm.js)."""
        session = app.state.sessions.resolve(ws.cookies.get(COOKIE_NAME))
        if session is None or not origin_allowed(ws.headers, app.state.public_url()):
            await ws.close(code=4401)
            return
        # Закрытие до accept браузер видит как код 1006, поэтому причину
        # вошедшему пользователю сообщаем после установки соединения.
        client_host = ws.client.host if ws.client else None
        if not is_secure_transport(ws.url.scheme, client_host, app.state.public_url()):
            await ws.accept()
            await ws.close(code=4403)
            return
        try:
            found = runtime.store.get(iid)
        except NotFound:
            found = None
        if not found:
            await ws.accept()
            await ws.close(code=4404)
            return
        cols = dimension(query_int(ws.query_params.get("cols")), 80, 500)
        rows = dimension(query_int(ws.query_params.get("rows")), 24, 500)
        loop = asyncio.get_running_loop()
        output: asyncio.Queue = asyncio.Queue()
        # Сеанс SSH - только после accept: отмена во время accept не оставит его без владельца.
        await ws.accept()
        term = terminal_manager.start(iid, loop, output, cols, rows)
        if term is None:
            await ws.close(code=4429, reason="Превышен лимит одновременных терминалов")
            return
        try:
            sender = asyncio.create_task(terminal_output(ws, output, term))
            receiver = asyncio.create_task(terminal_receive(ws, term, cols, rows))
            await asyncio.wait({sender, receiver}, return_when=asyncio.FIRST_COMPLETED)
            for task in (sender, receiver):
                if not task.done():
                    task.cancel()
            await asyncio.gather(sender, receiver, return_exceptions=True)
        finally:
            terminal_manager.finish(term)
            try:
                await ws.close()
            except (RuntimeError, WebSocketDisconnect):
                pass

    # --- Удалённый экран (VNC через браузер) -------------------------------------------------

    @app.websocket("/ws/vnc/{iid}")
    async def ws_vnc(ws: WebSocket, iid: str) -> None:
        """WebSocket <-> RFB прокси для noVNC: прямой VNC или Veyon RFB."""
        session = app.state.sessions.resolve(ws.cookies.get(COOKIE_NAME))
        if session is None and ws.query_params.get("vt"):
            from core.web.vnc_access import verify_vnc_access

            # Ссылка ноды: экран только этого хоста, от имени подключившейся ноды.
            if verify_vnc_access(ws.query_params.get("vt", ""), iid):
                session = Session(token_hash="", owner="vnc-viewer", fingerprint="")
        if session is None or not origin_allowed(ws.headers, app.state.public_url()):
            await ws.close(code=4401)
            return
        mode = ws.query_params.get("mode")
        if mode not in ("vnc", "krfb", "veyon"):
            await ws.close(code=4400, reason="Параметр mode обязателен (vnc|krfb|veyon)")
            return
        veyon_section = runtime.settings_store.document().get("veyon")
        if mode == "veyon" and isinstance(veyon_section, dict) and veyon_section.get("rfb_bridge_enabled", True) is False:
            await ws.close(code=4503, reason="RFB bridge отключён")
            return
        try:
            host = runtime.store.get(iid)
        except NotFound:
            await ws.close(code=4404, reason="Устройство не найдено")
            return
        address = str(host.get("host") or "")
        if not address:
            await ws.close(code=4404, reason="У хоста нет адреса")
            return
        requested = ws.headers.get("sec-websocket-protocol", "")
        subprotocol = "binary" if "binary" in requested else None
        await ws.accept(subprotocol=subprotocol)
        username = session.owner
        device = Device.from_host(host)
        sock = None
        stream = reader = None
        try:
            if mode == "veyon":
                endpoint = runtime.veyon.endpoint()
                key_file = runtime.veyon.find_key_file(endpoint.key_name)
                if key_file is None:
                    await ws.close(code=4503, reason="Закрытый ключ Veyon не найден")
                    return
                try:
                    key_data = await asyncio.to_thread(lambda: open(key_file, encoding="utf-8").read())
                except OSError:
                    await ws.close(code=4503, reason="Не удалось прочитать закрытый ключ Veyon")
                    return
                key_name = Path(key_file).parent.name
                from core.veyon.rfb_bridge import (RfbClientFilter, VeyonAccessControlError, VeyonAuthError,
                                                   VeyonRFBError, VeyonRFBHandshake)

                handshake = VeyonRFBHandshake(host=address, port=int(endpoint.server_port), key_data=key_data,
                                              key_name=key_name, username=username)
                try:
                    sock, server_init = await asyncio.wrap_future(rfb_executor().submit(
                        handshake.connect, metadata={"type": "web_rfb", "mode": "veyon", "host": address,
                                                     "device": host.get("name") or address, "source": "web"}))
                except VeyonAuthError as error:
                    await ws.close(code=4503, reason=close_reason(f"Вход Veyon отклонён: {error}"))
                    return
                except VeyonAccessControlError as error:
                    await ws.close(code=4503, reason=close_reason(f"Доступ отклонён на хосте: {error}"))
                    return
                except (VeyonRFBError, OSError) as error:
                    await ws.close(code=4503, reason=close_reason(f"Ошибка RFB: {error}"))
                    return
                sock.setblocking(False)
                try:
                    sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                except OSError:
                    pass
                # Сообщения Veyon (тип 41) идут в браузер как есть: noVNC пропускает их сам.
                loop = asyncio.get_running_loop()
                client_filter = RfbClientFilter()
                # После Veyon handshake клиенту подменяют стандартный RFB 3.8 handshake.
                client_buf = bytearray()

                async def drain_client(n: int) -> bytes:
                    while len(client_buf) < n:
                        data = await ws.receive_bytes()
                        if not data:
                            raise WebSocketDisconnect()
                        client_buf.extend(data)
                    out = bytes(client_buf[:n])
                    del client_buf[:n]
                    return out

                await ws.send_bytes(b"RFB 003.008\n")
                await drain_client(12)
                await ws.send_bytes(bytes([0x01, 0x01]))
                await drain_client(1)
                await ws.send_bytes(b"\x00\x00\x00\x00")
                await drain_client(1)
                await ws.send_bytes(server_init)
                if client_buf:
                    allowed = client_filter.feed(bytes(client_buf))
                    client_buf.clear()
                    if allowed:
                        await loop.sock_sendall(sock, allowed)

                async def to_server() -> None:
                    while True:
                        data = await ws.receive_bytes()
                        if not data:
                            return
                        # Прокси Veyon закрывает соединение на любом другом сообщении.
                        allowed = client_filter.feed(data)
                        if allowed:
                            await loop.sock_sendall(sock, allowed)

            elif mode == "vnc":
                from core.hosts import screen

                # Экран хоста: TLS с ключом ядра (без пароля, его вход ведёт ядро), без TLS - как прежде.
                port = vnc_port_of(host)
                try:
                    reader, writer, banner, _tls = await screen.open_stream(address, port, iid)
                except (OSError, EOFError, ValueError, asyncio.IncompleteReadError):
                    await ws.close(code=4503, reason="VNC connect failed")
                    return
                stream = writer
                await ws.send_bytes(banner)

                async def to_server() -> None:
                    while True:
                        data = await ws.receive_bytes()
                        if not data:
                            return
                        writer.write(data)
                        await writer.drain()

            else:
                port = vnc_port_of(host)
                try:
                    sock = await asyncio.wrap_future(rfb_executor().submit(
                        socket.create_connection, (address, port), 10.0,
                        metadata={"type": "web_rfb", "mode": mode, "host": address,
                                  "device": host.get("name") or address, "source": "web"}))
                except OSError:
                    await ws.close(code=4503, reason="KRFB connect failed" if mode == "krfb" else "VNC connect failed")
                    return
                sock.setblocking(False)
                try:
                    sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                except OSError:
                    pass
                loop = asyncio.get_running_loop()

                async def to_server() -> None:
                    while True:
                        data = await ws.receive_bytes()
                        if not data:
                            return
                        await loop.sock_sendall(sock, data)

            async def to_client() -> None:
                while True:
                    data = await (reader.read(65536) if stream is not None else loop.sock_recv(sock, 65536))
                    if not data:
                        return
                    await ws.send_bytes(data)

            tasks = [asyncio.create_task(to_server()), asyncio.create_task(to_client())]
            try:
                await asyncio.wait(tasks, return_when=asyncio.FIRST_COMPLETED)
            finally:
                for task in tasks:
                    if not task.done():
                        task.cancel()
                await asyncio.gather(*tasks, return_exceptions=True)
        except WebSocketDisconnect:
            pass
        except Exception as error:  # noqa: BLE001
            log.warning("Веб: VNC WebSocket %s: %s", iid, error, exc_info=True)
        finally:
            if stream is not None:
                stream.close()
            if sock is not None:
                try:
                    sock.close()
                except OSError:
                    pass

    # --- WebSocket выполнения ----------------------------------------------------------

    @app.websocket("/ws/execute")
    async def ws_execute(ws: WebSocket) -> None:
        session = app.state.sessions.resolve(ws.cookies.get(COOKIE_NAME))
        if session is None or not origin_allowed(ws.headers, app.state.public_url()):
            await ws.close(code=4401)
            return
        owner = session.owner
        jobs.set_loop(asyncio.get_running_loop())
        viewer_job_id = ws.query_params.get("job_id")
        try:
            last_seq = int(ws.query_params.get("last_seq", 0) or 0)
        except (TypeError, ValueError):
            last_seq = 0
        await ws.accept()
        out_queue: asyncio.Queue = asyncio.Queue()
        current: dict[str, Any] = {"job": None, "queue": None, "relay": None}

        async def sender() -> None:
            while True:
                item = await out_queue.get()
                if item is None:
                    break
                try:
                    await ws.send_json(item)
                except Exception:  # noqa: BLE001 - соединение закрыто
                    break

        sender_task = asyncio.create_task(sender())

        async def stop_subscription() -> None:
            job, queue, relay = current["job"], current["queue"], current["relay"]
            if job is not None and queue is not None:
                jobs.unsubscribe(job.id, queue)
            if relay is not None:
                relay.cancel()
            current["queue"] = current["relay"] = None

        async def subscribe(job, since: int) -> None:
            """Подписка, затем снимок состояний и пропущенные события; живые - без повторов."""
            queue = jobs.subscribe(job.id)
            if queue is None:
                return
            current["queue"] = queue
            replay = await asyncio.to_thread(jobs.events_since, job.id, since)
            if replay is None:
                return
            if replay["truncated"] and replay["events"] and since < replay["events"][0]["seq"]:
                await out_queue.put({"type": "truncated", "job_id": job.id,
                                     "message": "Часть истории вывода утеряна (буфер переполнен)"})
            replayed = {e["seq"] for e in replay["events"]}
            for state in (replay.get("host_states") or {}).values():
                if state.get("seq") not in replayed:
                    await out_queue.put({**state, "snapshot": True})
            sent = since
            for event in replay["events"]:
                await out_queue.put(event)
                sent = max(sent, event["seq"])
            if replay["status"] in FINISHED_STATES:
                jobs.unsubscribe(job.id, queue)
                current["queue"] = None
                # События, пришедшие между подпиской и снимком, уже в очереди: дослать их.
                while not queue.empty():
                    evt = queue.get_nowait()
                    if evt.seq > sent:
                        await out_queue.put(evt.to_dict())
                        sent = evt.seq
                return

            async def relay() -> None:
                nonlocal sent
                while True:
                    evt = await queue.get()
                    if evt.seq > sent:
                        sent = evt.seq
                        await out_queue.put(evt.to_dict())

            current["relay"] = asyncio.create_task(relay())

        async def start_execution(msg: dict) -> None:
            from core.commands.env import config as command_config
            from core.commands.schema import task_error

            task_iid = msg.get("task_iid")
            device_iids = msg.get("hosts", [])
            params = msg.get("params") or {}
            tokens = msg.get("uploads") or {}
            if not isinstance(params, dict):
                await out_queue.put({"type": "error", "message": "Параметры команды должны быть словарем"})
                return
            if not isinstance(tokens, dict):
                await out_queue.put({"type": "error", "message": "Некорректный список загруженных файлов"})
                return
            if not task_iid or not isinstance(device_iids, list) or not device_iids:
                await out_queue.put({"type": "error", "message": "Не указана задача или устройства"})
                return
            task = runtime.commands.find(str(task_iid))
            if not task:
                await out_queue.put({"type": "error", "message": f"Задача iid={task_iid} не найдена"})
                return
            error = task_error(task)
            if error:
                await out_queue.put({"type": "error", "message": f"Ошибка разбора команд: {error}"})
                return
            missing = missing_task_params(task, params, tokens)
            if missing:
                await out_queue.put({"type": "error", "message": "Не заполнены параметры: " + ", ".join(missing)})
                return
            targets = []
            for iid in dict.fromkeys(i for i in device_iids if isinstance(i, str)):
                try:
                    targets.append(runtime.store.get(iid))
                except NotFound:
                    await out_queue.put({"type": "error", "device_iid": iid,
                                         "message": f"Устройство iid={iid} не найдено"})
            if not targets:
                await out_queue.put({"type": "finished", "summary": {"success": 0, "error": 0, "total": 0}})
                return
            clean = {str(k): "" if v is None else str(v) for k, v in params.items()}
            timeout = task.get("timeout", msg.get("timeout", command_config.app.ssh.command_timeout))
            try:
                clean.update(uploads.claim(owner, str(task_iid), task.get("params", []), tokens))
            except ValueError as claim_error:
                await out_queue.put({"type": "error", "message": str(claim_error)})
                return

            def release_uploads() -> None:
                for token in tokens.values():
                    uploads.discard(token)

            try:
                job = jobs.start(owner, task, targets, clean, timeout, on_done=release_uploads)
            except Exception as start_error:  # noqa: BLE001 - причина уходит браузеру
                release_uploads()
                log.exception("Веб: ошибка запуска задания")
                await out_queue.put({"type": "error", "message": f"Ошибка запуска: {start_error}"})
                return
            current["job"] = job
            await subscribe(job, 0)

        try:
            if viewer_job_id:
                job = jobs.get(viewer_job_id)
                if job is None:
                    await out_queue.put({"type": "error", "message": "Задание не найдено"})
                elif job.owner != owner:
                    await out_queue.put({"type": "error", "message": "Доступ к чужому заданию запрещён"})
                else:
                    current["job"] = job
                    await subscribe(job, last_seq)
            while True:
                msg = await ws.receive_json()
                if not isinstance(msg, dict):
                    continue
                action = msg.get("action")
                if action == "execute":
                    if viewer_job_id:
                        await out_queue.put({"type": "error", "message": "Это соединение для просмотра задания. "
                                                                         "Откройте основную страницу для запуска."})
                        continue
                    await stop_subscription()
                    try:
                        await start_execution(msg)
                    except Exception as start_error:  # noqa: BLE001 - соединение остаётся открытым
                        log.exception("Веб: ошибка запуска задания")
                        await out_queue.put({"type": "error", "message": f"Ошибка запуска: {start_error}"})
                elif action == "abort":
                    if current["job"] is not None:
                        jobs.abort(current["job"].id)
                elif action == "input":
                    job = current["job"]
                    if job is not None and isinstance(msg.get("iid"), str) and isinstance(msg.get("text"), str):
                        jobs.send_input(job.id, msg["iid"], msg["text"])
                elif action == "ping":
                    await out_queue.put({"type": "pong"})
        except WebSocketDisconnect:
            pass
        except Exception as error:  # noqa: BLE001
            log.debug("Веб: WebSocket заданий: %s", error)
        finally:
            # Отключение не прерывает задание: только отписка.
            await stop_subscription()
            await out_queue.put(None)
            await sender_task

class LiveClient:
    """Поток живых статусов одной страницы: набор хостов и ещё не отправленные изменения."""

    def __init__(self, loop: asyncio.AbstractEventLoop) -> None:
        self.loop = loop
        # Читается из потока проверок: замена целиком, без изменения на месте.
        self.wanted: frozenset[str] = frozenset()
        self.pending: dict[str, bool | None] = {}
        self.wake = asyncio.Event()

    def offer(self, iid: str, online: bool | None) -> None:
        """В цикле событий: изменения одного хоста схлопываются до последнего."""
        if iid in self.wanted:
            self.pending[iid] = online
            self.wake.set()


def close_reason(text: str, limit: int = 120) -> str:
    """Причина закрытия WebSocket не длиннее кадра закрытия (125 байт UTF-8)."""
    data = text.encode("utf-8")
    if len(data) <= limit:
        return text
    return data[:limit].decode("utf-8", errors="ignore").rstrip() + "…"


def query_int(value: str | None) -> int | None:
    """Целое из параметра адреса (строки цифр), иначе None."""
    return int(value) if value and value.isdigit() and len(value) <= 6 else None


def dimension(value: Any, default: int, limit: int) -> int:
    """Размер окна приходит от браузера: bool и выход за пределы отбрасываются."""
    if type(value) is not int or not 1 <= value <= limit:
        return default
    return value


async def terminal_output(ws: WebSocket, output: asyncio.Queue, term: Any) -> None:
    """Отправлять вывод бинарными кадрами; после кадра «released» - поток читает дальше."""
    while True:
        item = await output.get()
        if item is None:
            break
        await ws.send_bytes(item)
        term.released()
    message: dict[str, Any] = {"type": "closed"}
    if term.error:
        message["error"] = term.error
    await ws.send_text(json.dumps(message, ensure_ascii=False))


async def terminal_receive(ws: WebSocket, term: Any, cols: int, rows: int) -> None:
    """Ввод и размер окна; запись в канал ждёт в пуле, а не в цикле событий."""
    while True:
        message = await ws.receive()
        if message.get("type") == "websocket.disconnect":
            return
        data = message.get("bytes")
        if data:
            await asyncio.to_thread(term.send, data)
            continue
        text = message.get("text")
        if not text:
            continue
        try:
            control = json.loads(text)
        except ValueError:
            continue
        if isinstance(control, dict) and control.get("type") == "resize":
            new_cols, new_rows = control.get("cols"), control.get("rows")
            # Неверный размер пропускается, PTY остаётся прежним.
            if dimension(new_cols, 0, 500) and dimension(new_rows, 0, 500):
                await asyncio.to_thread(term.resize, new_cols, new_rows)

