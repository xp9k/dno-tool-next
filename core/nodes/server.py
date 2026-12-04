"""Сервер ноды: HTTPS-сервер федерации на `nodes.listen_port` в процессе ядра (протокол 2).

Подключаются другие копии dno-tool (операторы). Доступ односторонний: кто знает
ключ доступа этой ноды, тот подключается (challenge-response, ответ - HMAC секрета,
привязанный к ключу сервера); владелец служебного мастер-ключа - подписью Ed25519.
Дальше - токен сессии (`Authorization: Node <токен>`). TLS 1.3, сертификат ноды
детерминирован из её ключа (`core.nodes.transport`).

Живое состояние идёт одним WebSocket `/api/node/stream`: это поток событий ядра от
имени клиента `node:<владелец сессии>` - с номерами и досылкой (`?since=`), с подписками
статусов и миниатюр (снимаются при отключении), с событиями заданий по подписке.
REST - только действия:
- `GET /api/node/hello`, `POST /api/node/challenge`, `POST /api/node/verify` - рукопожатие;
- `GET /api/node/hosts` - {revision, tree}; `POST /api/node/hosts` - add, update, delete;
- `POST /api/node/execute`, `.../{id}/abort`, `.../{id}/input` - задания;
- `POST /api/node/veyon` - функции Veyon и управления;
- `GET /api/node/host_info/{iid}` - сведения для подсказки;
- `GET|POST /api/node/device-info/{iid}`, `POST /api/node/device-info/{request_id}/release` - карточка
  устройства: кэш, запуск сбора и отказ от него (ход и итог - события `device_info.*` потока, только
  сборы этой сессии);
- `GET /api/node/vnc/{iid}` - адрес страницы экрана на веб-сервере ноды (токен `vt`);
- `GET /api/node/vnc/{iid}/params`, `POST /api/node/vnc/{iid}/screens`, WebSocket
  `/api/node/vnc/{iid}/tunnel` - окно VNC оператора: порт и пароль, мониторы, поток RFB
  к серверу VNC хоста (байты как есть, `core.nodes.tunnel`);
- `POST /api/node/killswitch`, `/block`, `/unblock` - очистка и блокировка копии.

Поток: сервер шлёт `hello` {seq, hosts_revision}, при потере досылки - `resync`, затем
`hosts.changed` {revision}, `status.changed` {items} (только подписанные хосты),
`thumbnail.frame`, `host_info.updated`, `job` {job_id, ...событие задания}. Клиент шлёт
`{"type": "status", "iids"}`, `{"type": "thumbnails", "iids", "width"}`,
`{"type": "job", "job_id", "since"}`, `{"type": "ping"}`.
"""

from __future__ import annotations

import asyncio
import json
import logging
import socket
import threading
from core.context import BindContextMiddleware, CtxThread
from typing import Any, Callable

from fastapi import Depends, FastAPI, HTTPException, Request, WebSocket, WebSocketDisconnect
from starlette.concurrency import run_in_threadpool

from core.errors import CoreError, NotFound
from core.net.port_owner import suggested_port
from core.nodes.models import (
    NodeBodyLimitMiddleware,
    NodeChallengePayload,
    NodeExecutePayload,
    NodeFeaturePayload,
    NodeHostsPayload,
    NodeInputPayload,
    NodeVerifyPayload,
    NodeVncScreensPayload,
    validate_node_payload,
)
from core.nodes.service import CHALLENGE_TTL_SEC, PROTOCOL_VERSION, TOKEN_TTL_SEC, NodeService, NodeSession

log = logging.getLogger(__name__)

STATE_EVENT = "nodes.server"
# Закрытие потока: нет сессии, сессия отозвана, ядро завершается, клиент не успевает читать.
CLOSE_UNAUTHORIZED = 4401
CLOSE_REVOKED = 4403
CLOSE_OVERFLOW = 4008
HOST_NODE_FIELDS = ("iid", "name", "host", "port", "mac_address", "credential_iid", "use_sudo", "locale",
                    "vnc_port", "thumbnail_backend")
HOST_CONTROL_FEATURES = ("power_on", "reboot", "powerdown", "logoff", "login_ssh", "ssh_lock", "ssh_unlock",
                         "ssh_lock_input", "ssh_unlock_input")
VEYON_FEATURES = ("lock", "unlock", "restart_service", "logoff_webapi", "lock_input", "unlock_input", "login",
                  "website", "start_app", "message")
KRFB_FEATURES = ("krfb_restart", "krfb_password")


def strip_host_for_node(host: dict[str, Any]) -> dict[str, Any]:
    """Поля хоста для нод-пиров: без логинов и паролей (они остаются на ноде-владельце)."""
    return {k: v for k, v in host.items() if k in HOST_NODE_FIELDS and (v is not None or k == "thumbnail_backend")}


def _is_host_leaf(node: Any) -> bool:
    return isinstance(node, dict) and "host" in node and "name" in node


def node_tree(raw: Any) -> list[Any]:
    """Дерево hosts.json для нод-пиров: папка - список, одиночный хост - в списке."""
    def normalize(node: Any) -> Any:
        if _is_host_leaf(node):
            return strip_host_for_node(node)
        if isinstance(node, dict):
            out: dict[str, Any] = {}
            for key, value in node.items():
                if isinstance(value, list):
                    out[key] = [normalize(child) for child in value]
                elif _is_host_leaf(value):
                    out[key] = [strip_host_for_node(value)]
                else:
                    out[key] = []
            return out
        return node

    return [normalize(item) for item in (raw or [])]


def create_node_app(runtime: Any, service: NodeService) -> FastAPI:
    """Приложение сервера ноды; службы ядра берутся из `runtime` при каждом запросе."""
    from core.events import CLOSE_EVENT
    from core.web.config import load_web_config
    from core.web.jobs import WebJobManager
    from protocol.models import EventType

    app = FastAPI(title="DNO Tool Node API", docs_url=None, redoc_url=None, openapi_url=None)
    app.add_middleware(NodeBodyLimitMiddleware)
    # Задания, сведения и туннели ноды берут настройки SSH и учётные данные из контекста runtime.
    app.add_middleware(BindContextMiddleware, ctx=runtime.ctx)
    jobs = WebJobManager(runtime._execution_threads,
                         lambda: load_web_config(runtime.settings_store).job_ttl_minutes)
    app.state.jobs = jobs
    # Открытые потоки по владельцу сессии: отзыв ключа доступа закрывает их.
    streams: dict[str, set[WebSocket]] = {}
    streams_lock = threading.Lock()
    # Сборы карточки устройства по владельцу сессии: их события уходят в его поток.
    device_requests: dict[str, set[str]] = {}
    # Туннели окон VNC по владельцу сессии: отзыв ключа доступа закрывает и их.
    tunnels: dict[str, set[WebSocket]] = {}
    loop_holder: dict[str, asyncio.AbstractEventLoop] = {}

    def revoke_streams(owners: list[str], kind: str | None) -> None:
        """Отзыв сессий: потоки отозванных владельцев закрываются, ссылки экрана гаснут."""
        from core.web.vnc_access import revoke_all_vnc_access, revoke_vnc_owner

        if kind is None:
            revoke_all_vnc_access()
        else:
            for owner in owners:
                revoke_vnc_owner(owner)
        with streams_lock:
            sockets = [ws for owner in owners for group in (streams, tunnels) for ws in group.get(owner, ())]
        loop = loop_holder.get("loop")
        if loop is None:
            return
        for ws in sockets:
            asyncio.run_coroutine_threadsafe(_close_quietly(ws, CLOSE_REVOKED, "access revoked"), loop)

    service.add_revoke_listener(revoke_streams)

    @app.on_event("startup")
    async def startup() -> None:
        loop_holder["loop"] = asyncio.get_running_loop()
        jobs.set_loop(asyncio.get_running_loop())

    @app.on_event("shutdown")
    async def shutdown() -> None:
        jobs.shutdown()

    def session_of(header: str | None) -> NodeSession | None:
        header = header or ""
        return service.sessions.get_session(header[5:].strip()) if header.startswith("Node ") else None

    async def require_node(request: Request) -> NodeSession:
        if not (request.headers.get("Authorization") or "").startswith("Node "):
            raise HTTPException(401, "Требуется заголовок Authorization: Node <token>")
        session = session_of(request.headers.get("Authorization"))
        if session is None:
            raise HTTPException(401, "Сессия истекла или недействительна")
        return session

    def require_not_banned() -> None:
        from core.nodes.ban import BAN_MESSAGE, is_banned

        if is_banned():
            raise HTTPException(403, BAN_MESSAGE)

    def host_or_404(iid: str) -> dict[str, Any]:
        try:
            return runtime.store.get(iid)
        except NotFound:
            raise HTTPException(404, "Устройство не найдено") from None

    @app.get("/api/node/instance")
    def instance(request: Request) -> dict[str, Any]:
        """Сведения о себе для соседних ядер этого компьютера: кто занял порт (core.net.port_owner)."""
        from core.net.port_owner import is_loopback

        if not is_loopback(request.client.host if request.client else None):
            raise HTTPException(404, "Не найдено")
        return {**runtime.instance_info(), "role": "node"}

    # --- Рукопожатие ----------------------------------------------------------------

    @app.get("/api/node/hello")
    async def hello() -> dict[str, Any]:
        from core.nodes.master import master_key_enabled
        from protocol import __version__

        return {
            "protocol": PROTOCOL_VERSION,
            "pubkey": await run_in_threadpool(service.get_public_key_str),
            "fingerprint": service.get_fingerprint(),
            # Имя ноды - имя компьютера (операторы видят его в дереве).
            "name": socket.gethostname(),
            "version": __version__,
            "capabilities": {"master_key": master_key_enabled()},
            "thumbnail_backends": ["veyon", "vnc"],
        }

    @app.post("/api/node/challenge")
    async def challenge(payload: dict[str, Any]) -> dict[str, Any]:
        validate_node_payload(NodeChallengePayload, payload or {})
        value = service.sessions.create_challenge()
        if value is None:
            raise HTTPException(503, "Слишком много незавершённых подключений")
        return {"challenge": value, "expires": CHALLENGE_TTL_SEC}

    @app.post("/api/node/verify")
    async def verify(payload: dict[str, Any]) -> dict[str, Any]:
        """`proof` - HMAC секрета ключа доступа, `master_signature` - подпись мастер-ключом; ровно одно."""
        payload = validate_node_payload(NodeVerifyPayload, payload)
        proof = payload.get("proof")
        master_signature = payload.get("master_signature")
        if (proof is None) == (master_signature is None):
            raise HTTPException(400, "Требуется ровно одно из proof, master_signature")
        if not service.sessions.take_challenge(payload["challenge"]):
            raise HTTPException(403, "Challenge недействителен или истёк")
        challenge_bytes = bytes.fromhex(payload["challenge"])
        server_pubkey = service.get_public_key_str()
        if proof is not None:
            from core.nodes.crypto import verify_access_proof

            if not verify_access_proof(service.get_access_secret(), server_pubkey, challenge_bytes, proof):
                raise HTTPException(403, "Ключ доступа не подходит")
            kind = "key"
        else:
            from core.nodes.master import verify_master_challenge

            if not verify_master_challenge(server_pubkey, challenge_bytes, master_signature):
                raise HTTPException(403, "Ключ доступа не подходит")
            kind = "master"
        client_name = payload.get("client_name", "")
        token = service.sessions.create_session(f"{kind}-{payload['client_id']}", kind, client_name)
        if client_name:
            log.info("Сервер ноды: подключение ноды «%s»", client_name)
        return {"token": token, "ttl": TOKEN_TTL_SEC}

    # --- Хосты ------------------------------------------------------------------------

    @app.get("/api/node/hosts")
    async def hosts(session: NodeSession = Depends(require_node)) -> dict[str, Any]:
        """Дерево хостов ноды без учётных данных и его ревизия (смена - событие потока hosts.changed)."""
        revision, _ = runtime.store.snapshot()
        return {"revision": revision, "tree": node_tree(runtime.store.export_file_data())}

    @app.post("/api/node/hosts")
    async def hosts_crud(payload: dict[str, Any], session: NodeSession = Depends(require_node)) -> dict:
        """{"op": "add"|"update"|"delete", ...}; ответ {"ok", "message", "device"?}."""
        payload = validate_node_payload(NodeHostsPayload, payload)
        op = payload["op"]
        store = runtime.store

        def run() -> dict[str, Any]:
            try:
                if op == "add":
                    device = dict(payload.get("device") or {})
                    device.pop("iid", None)
                    created = store.add_node_host(device, payload.get("folder") or "")
                    return {"ok": True, "message": f"Устройство {created['host']} добавлено",
                            "device": strip_host_for_node(created)}
                if op == "update":
                    device = {k: v for k, v in (payload.get("device") or {}).items() if k != "iid"}
                    _revision, updated = store.update_host(payload["iid"], device, None)
                    return {"ok": True, "message": "Устройство обновлено", "device": strip_host_for_node(updated)}
                store.delete_host(payload["iid"], None)
                return {"ok": True, "message": "Устройство удалено"}
            except CoreError as error:
                return {"ok": False, "message": error.message}

        return await run_in_threadpool(run)

    # --- Поток событий ---------------------------------------------------------------

    @app.websocket("/api/node/stream")
    async def stream(ws: WebSocket, since: int | None = None) -> None:
        await ws.accept()
        session = session_of(ws.headers.get("authorization"))
        if session is None:
            await ws.close(code=CLOSE_UNAUTHORIZED, reason="unauthorized")
            return
        owner, client_id = session.owner, "node:" + session.owner
        loop = asyncio.get_running_loop()
        hub = runtime.hub
        sub, backlog, seq = hub.subscribe(loop, since)
        runtime.client_stream_opened(client_id)
        with streams_lock:
            streams.setdefault(owner, set()).add(ws)
        send_lock = asyncio.Lock()
        job_tasks: dict[str, asyncio.Task] = {}

        async def send(message: dict[str, Any]) -> None:
            async with send_lock:
                await ws.send_text(json.dumps(message, ensure_ascii=False, default=str))

        def subscribed() -> set[str]:
            return runtime.status_subscription(client_id)

        def relay(event: dict[str, Any]) -> dict[str, Any] | None:
            """Событие ядра для оператора или None: только его подписки и общие изменения хостов."""
            kind, data = event.get("type"), event.get("data") or {}
            if kind == EventType.HOSTS_CHANGED:
                return {"type": kind, "seq": event.get("seq"), "data": {"revision": data.get("revision")}}
            if kind == EventType.STATUS_CHANGED:
                wanted = subscribed()
                items = [item for item in data.get("items", []) if item.get("iid") in wanted]
                return {"type": kind, "seq": event.get("seq"), "data": {"items": items}} if items else None
            if kind == EventType.THUMBNAIL_FRAME and data.get("client_id") == client_id:
                return {"type": kind, "data": {k: v for k, v in data.items() if k != "client_id"}}
            if kind == "host_info.updated" and data.get("iid") in subscribed():
                return {"type": kind, "seq": event.get("seq"), "data": data}
            if isinstance(kind, str) and kind.startswith("device_info."):
                with streams_lock:
                    mine = data.get("request_id") in device_requests.get(owner, set())
                    if mine and kind == "device_info.finished":
                        device_requests[owner].discard(data.get("request_id"))
                return {"type": kind, "seq": event.get("seq"), "data": data} if mine else None
            return None

        async def follow_job(job_id: str, since_seq: int) -> None:
            """События задания: пропущенное с since_seq, затем живые (без повторов по seq)."""
            queue = jobs.subscribe(job_id)
            if queue is None:
                return
            try:
                backlog_ = await asyncio.to_thread(jobs.events_since, job_id, since_seq)
                last = since_seq
                for event in (backlog_ or {}).get("events", []):
                    last = max(last, int(event["seq"]))
                    await send({"type": "job", "data": {"job_id": job_id, **event}})
                while True:
                    evt = await queue.get()
                    if evt.seq <= last:
                        continue
                    last = evt.seq
                    await send({"type": "job", "data": {"job_id": job_id, **evt.to_dict()}})
                    if evt.type in ("finished", "aborted", "error"):
                        return
            finally:
                jobs.unsubscribe(job_id, queue)

        async def handle(message: dict[str, Any]) -> None:
            kind = message.get("type")
            if kind == "ping":
                await send({"type": "pong"})
            elif kind == "status":
                known = {h.get("iid") for h in runtime.store.hosts()}
                iids = [iid for iid in message.get("iids") or [] if isinstance(iid, str) and iid in known]
                runtime.set_status_subscription(client_id, iids[:4096])
                # Уже известные статусы - сразу, не дожидаясь следующей проверки.
                wanted = set(iids)
                items = [entry for entry in runtime.status.snapshot()
                         if entry["iid"] in wanted and entry.get("online") is not None] if runtime.status else []
                if items:
                    await send({"type": EventType.STATUS_CHANGED, "data": {"items": items}})
            elif kind == "thumbnails":
                width = message.get("width")
                width = width if type(width) is int and 32 <= width <= 2048 else 256
                known = {h.get("iid") for h in runtime.store.hosts()}
                iids = [iid for iid in message.get("iids") or [] if isinstance(iid, str) and iid in known]
                runtime.set_thumbnail_subscription(client_id, iids[:4096], width)
            elif kind == "job":
                job_id, since_seq = message.get("job_id"), message.get("since", 0)
                job = jobs.get(job_id) if isinstance(job_id, str) else None
                if job is None or job.owner != f"node:{owner}" or type(since_seq) is not int:
                    await send({"type": "job", "data": {"job_id": job_id, "type": "error",
                                                        "message": "Задание не найдено"}})
                elif job_id not in job_tasks or job_tasks[job_id].done():
                    job_tasks[job_id] = asyncio.create_task(follow_job(job_id, since_seq))

        try:
            await send({"type": EventType.HELLO, "seq": seq,
                        "data": {"seq": seq, "hosts_revision": runtime.store.revision}})
            if backlog is None:
                await send({"type": EventType.RESYNC, "seq": seq, "data": {}})
            else:
                for event in backlog:
                    message = relay(event)
                    if message is not None:
                        await send(message)

            async def pump() -> None:
                while True:
                    event = await sub.queue.get()
                    if event is CLOSE_EVENT:
                        await ws.close(code=1001, reason="core shutdown")
                        return
                    if sub.overflowed:
                        await ws.close(code=CLOSE_OVERFLOW, reason="overflow")
                        return
                    message = relay(event)
                    if message is not None:
                        await send(message)

            async def receive() -> None:
                while True:
                    text = await ws.receive_text()
                    try:
                        message = json.loads(text)
                    except ValueError:
                        continue
                    if isinstance(message, dict):
                        await handle(message)

            tasks = [asyncio.create_task(pump()), asyncio.create_task(receive())]
            try:
                await asyncio.wait(tasks, return_when=asyncio.FIRST_COMPLETED)
            finally:
                for task in tasks:
                    task.cancel()
                await asyncio.gather(*tasks, return_exceptions=True)
        except (WebSocketDisconnect, RuntimeError):
            pass
        finally:
            for task in job_tasks.values():
                task.cancel()
            hub.unsubscribe(sub)
            with streams_lock:
                owned = streams.get(owner)
                if owned is not None:
                    owned.discard(ws)
                    if not owned:
                        streams.pop(owner, None)
            runtime.client_stream_closed(client_id)

    # --- Задания ------------------------------------------------------------------------

    def own_job(job_id: str, session: NodeSession) -> Any:
        job = jobs.get(job_id)
        if job is None or job.owner != f"node:{session.owner}":
            raise HTTPException(404, "Задание не найдено")
        return job

    @app.post("/api/node/execute")
    async def execute(payload: dict[str, Any], session: NodeSession = Depends(require_node),
                      _allowed: None = Depends(require_not_banned)) -> dict:
        """{"commands", "device_iids", "timeout"?, "params"?, "session"?, "desktop_session"?} -> {"job_id"}."""
        from core.commands.env import config as command_config

        payload = validate_node_payload(NodeExecutePayload, payload)
        params = payload.get("params") or {}
        hosts = []
        for iid in payload["device_iids"]:
            try:
                hosts.append(runtime.store.get(iid))
            except NotFound:
                continue
        if not hosts:
            raise HTTPException(404, "Ни одно устройство не найдено")
        timeout = int(payload.get("timeout") or command_config.app.ssh.command_timeout)
        task = {"iid": "", "name": "", "commands": payload["commands"], "session": bool(payload.get("session")),
                "desktop_session": bool(payload.get("desktop_session"))}
        clean = {str(k): "" if v is None else str(v) for k, v in params.items()}
        try:
            job = await run_in_threadpool(jobs.start, f"node:{session.owner}", task, hosts, clean, timeout)
        except RuntimeError:
            raise HTTPException(503, "Пул заданий недоступен") from None
        return {"job_id": job.id}

    @app.post("/api/node/execute/{job_id}/abort")
    async def execute_abort(job_id: str, session: NodeSession = Depends(require_node)) -> dict:
        own_job(job_id, session)
        if not jobs.abort(job_id):
            raise HTTPException(404, "Задание не найдено")
        return {"aborted": True}

    @app.post("/api/node/execute/{job_id}/input")
    async def execute_input(job_id: str, payload: dict[str, Any], session: NodeSession = Depends(require_node),
                            _allowed: None = Depends(require_not_banned)) -> dict:
        job = own_job(job_id, session)
        payload = validate_node_payload(NodeInputPayload, payload)
        device_iid = payload.get("device_iid") or (job.device_iids[0] if job.device_iids else "")
        if jobs.send_input(job_id, device_iid, payload.get("text", "")):
            return {"ok": True}
        return {"ok": False, "error": "Ввод не поддерживается"}

    # --- Функции Veyon и управления ----------------------------------------------------

    @app.post("/api/node/veyon")
    async def feature(payload: dict[str, Any], session: NodeSession = Depends(require_node),
                      _allowed: None = Depends(require_not_banned)) -> dict:
        """{"iid", "feature", "args"?} -> {"ok", "error"}."""
        from core.commands.device import Device

        payload = validate_node_payload(NodeFeaturePayload, payload)
        token = payload["feature"]
        args = payload.get("args") or {}
        host = host_or_404(payload["iid"])
        if token not in HOST_CONTROL_FEATURES + VEYON_FEATURES + KRFB_FEATURES:
            return {"ok": False, "error": f"Неизвестная фича: {token}"}

        def run() -> Any:
            device = Device.from_host(host)
            if token == "krfb_restart":
                return runtime.vnc_host.restart(device)
            if token == "krfb_password":
                return runtime.vnc_host.change_password(device, args.get("password", ""))
            if token == "start_app":
                return runtime.veyon.start_app(device, list(args.get("applications") or []))
            values = {
                "power_on": {"mac": args.get("mac") or ""},
                "login_ssh": {"username": args.get("username", ""), "password": args.get("password", "")},
                "login": {"username": args.get("username", ""), "password": args.get("password", "")},
                "website": {"url": args.get("url", "")},
                "message": {"text": args.get("text", "")},
            }.get(token, {})
            return runtime.features.call(token, host, {k: v for k, v in values.items() if v or k == "mac"})

        try:
            outcome = await run_in_threadpool(run)
        except CoreError as error:
            return {"ok": False, "error": error.message}
        except Exception as error:  # noqa: BLE001 - итог с текстом ошибки
            log.debug("Сервер ноды: функция %s: %s", token, error)
            return {"ok": False, "error": str(error)}
        return {"ok": bool(outcome.ok), "error": outcome.error}

    # --- Сведения и экран ----------------------------------------------------------------

    @app.get("/api/node/host_info/{iid}")
    async def host_info(iid: str, fields: str = "", session: NodeSession = Depends(require_node)) -> dict:
        """Поля оператора (`fields`, csv живых ключей) или, без них, поля подсказки этой ноды."""
        from core.web.host_info import collect_host_info

        host = host_or_404(iid)
        selected = [f.strip() for f in (fields or "").split(",") if f.strip()]
        return await collect_host_info(runtime, host, selected or None, source="nodes")

    @app.get("/api/node/device-info/{iid}")
    async def device_info_cached(iid: str, session: NodeSession = Depends(require_node)) -> dict:
        """Снимок карточки из кэша этой ноды и адрес SSH хоста с её стороны."""
        host_or_404(iid)
        service = runtime.device_info

        def run() -> dict[str, Any]:
            return {**service.cached(iid), "endpoint": service.endpoint(iid)}

        return await run_in_threadpool(run)

    @app.post("/api/node/device-info/{iid}")
    async def device_info_start(iid: str, payload: dict, session: NodeSession = Depends(require_node)) -> dict:
        """Сбор карточки устройства от имени оператора: {profile, names} -> {request_id, snapshot}."""
        host_or_404(iid)
        payload = payload if isinstance(payload, dict) else {}
        names = payload.get("names")
        def register(request_id: str) -> None:
            # Запрос - «свой» до первых событий сбора (иначе ранние события отбрасывались).
            with streams_lock:
                device_requests.setdefault(session.owner, set()).add(request_id)

        try:
            result = await run_in_threadpool(
                runtime.device_info.start, "node:" + session.owner, iid, str(payload.get("profile") or "full"),
                [str(n) for n in names] if isinstance(names, list) else None, register)
        except CoreError as error:
            raise HTTPException(422, error.message) from None
        return result

    @app.post("/api/node/device-info/{request_id}/release")
    async def device_info_release(request_id: str, session: NodeSession = Depends(require_node)) -> dict:
        with streams_lock:
            if request_id not in device_requests.get(session.owner, set()):
                return {"released": False}
            device_requests[session.owner].discard(request_id)
        return {"released": await run_in_threadpool(runtime.device_info.release, request_id, "node:" + session.owner)}

    @app.get("/api/node/vnc/{iid}")
    async def vnc_url(iid: str, request: Request, view: int = 0, session: NodeSession = Depends(require_node)) -> dict:
        """Адрес страницы экрана на веб-сервере этой ноды с токеном `vt` для этого хоста.

        Оператор открывает адрес в браузере; кадры через оператора не идут.
        """
        from urllib.parse import quote

        from core.web.config import has_web_accounts
        from core.web.urls import normalize_public_web_url, web_base_url
        from core.web.vnc_access import create_vnc_access

        host = host_or_404(iid)
        web = load_web_config(runtime.settings_store)
        if not web.enabled:
            return {"ok": False, "error": "Веб-сервер ноды отключён (Настройки → Веб-доступ)"}
        if not has_web_accounts(web):
            return {"ok": False, "error": "На ноде не настроены пользователи веб-доступа"}
        if not runtime.web.is_running:
            return {"ok": False, "error": "Веб-сервер ноды не запущен"}
        token = create_vnc_access(iid, owner=session.owner)
        node_host = request.url.hostname or (request.client.host if request.client else "")
        if ":" in node_host:
            node_host = f"[{node_host}]"
        try:
            base = normalize_public_web_url(web.public_url)
        except ValueError:
            return {"ok": False, "error": "Некорректный внешний HTTPS URL веб-сервера"}
        base = base or web_base_url(web, node_host)
        name = host.get("name") or host.get("host") or ""
        return {"ok": True, "url": f"{base}/vnc.html?iid={quote(iid, safe='')}&vt={quote(token, safe='')}"
                                   f"&view={1 if view else 0}&name={quote(str(name), safe='')}"}

    # --- Окно VNC оператора ------------------------------------------------------------

    @app.get("/api/node/vnc/{iid}/params")
    async def vnc_params(iid: str, session: NodeSession = Depends(require_node),
                         _allowed: None = Depends(require_not_banned)) -> dict:
        """Адрес, порт и пароль VNC хоста для окна VNC оператора (поток - `/api/node/vnc/{iid}/tunnel`)."""
        from core.services.vnc_host import host_vnc_endpoint

        host = host_or_404(iid)
        vnc = await run_in_threadpool(runtime.settings_store.vnc)
        return {"name": host.get("name") or "", **host_vnc_endpoint(host, vnc)}

    @app.post("/api/node/vnc/{iid}/screens")
    async def vnc_screens(iid: str, payload: dict[str, Any], session: NodeSession = Depends(require_node),
                          _allowed: None = Depends(require_not_banned)) -> dict:
        """Мониторы хоста по SSH для кадра {width, height} -> {"screens": [[x, y, w, h], ...]}."""
        from core.commands.device import Device

        payload = validate_node_payload(NodeVncScreensPayload, payload)
        host = host_or_404(iid)

        def run() -> list[Any]:
            return runtime.vnc_host.detect_screens(Device.from_host(host), payload["width"], payload["height"])

        return {"screens": [list(rect) for rect in await run_in_threadpool(run)]}

    @app.websocket("/api/node/vnc/{iid}/tunnel")
    async def vnc_tunnel(ws: WebSocket, iid: str) -> None:
        """Поток RFB окна VNC оператора к серверу VNC хоста этой ноды (двоичные сообщения как есть)."""
        from core.nodes.ban import BAN_MESSAGE, is_banned
        from core.nodes.tunnel import (CLOSE_FORBIDDEN, CLOSE_NOT_FOUND, CLOSE_UNAVAILABLE, CONNECT_TIMEOUT_SEC,
                                       close_reason, relay_tcp)
        from core.services.vnc_host import host_vnc_endpoint

        await ws.accept()
        session = session_of(ws.headers.get("authorization"))
        if session is None:
            await _close_quietly(ws, CLOSE_UNAUTHORIZED, "unauthorized")
            return
        if is_banned():
            await _close_quietly(ws, CLOSE_FORBIDDEN, close_reason(BAN_MESSAGE))
            return
        try:
            host = runtime.store.get(iid)
        except NotFound:
            await _close_quietly(ws, CLOSE_NOT_FOUND, "Устройство не найдено на ноде")
            return
        endpoint = host_vnc_endpoint(host, await run_in_threadpool(runtime.settings_store.vnc))
        address, port = endpoint["host"], endpoint["port"]
        if not address:
            await _close_quietly(ws, CLOSE_NOT_FOUND, "У хоста нет адреса")
            return
        try:
            reader, writer = await asyncio.wait_for(asyncio.open_connection(address, port), CONNECT_TIMEOUT_SEC)
        except ConnectionRefusedError:
            await _close_quietly(ws, CLOSE_UNAVAILABLE,
                                 close_reason(f"Порт {port} на {address} закрыт: VNC-сервер не запущен"))
            return
        except (OSError, asyncio.TimeoutError) as error:
            text = str(error) if isinstance(error, OSError) and str(error) else "не отвечает"
            await _close_quietly(ws, CLOSE_UNAVAILABLE, close_reason(f"Нода: {address}:{port} {text}"))
            return
        sock = writer.get_extra_info("socket")
        if sock is not None:
            try:
                sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            except OSError:
                pass
        owner = session.owner
        with streams_lock:
            tunnels.setdefault(owner, set()).add(ws)
        log.info("Сервер ноды: окно VNC «%s» -> %s:%s", session.client_name or owner, address, port)
        try:
            if await relay_tcp(ws, reader, writer):
                await _close_quietly(ws, 1000, "VNC-сервер закрыл соединение")
        except Exception as error:  # noqa: BLE001 - обрыв любой стороны завершает туннель
            log.debug("Сервер ноды: туннель VNC %s: %s", iid, error)
        finally:
            with streams_lock:
                owned = tunnels.get(owner)
                if owned is not None:
                    owned.discard(ws)
                    if not owned:
                        tunnels.pop(owner, None)
            writer.close()
            await _close_quietly(ws, 1000, "")

    # --- Очистка и блокировка ------------------------------------------------------------

    @app.post("/api/node/killswitch")
    async def killswitch(payload: dict[str, Any], session: NodeSession = Depends(require_node)) -> dict:
        """{"confirm": "WIPE"}: блокировка копии, очистка данных и завершение процесса."""
        if (payload or {}).get("confirm") != "WIPE" or len(payload) != 1:
            raise HTTPException(400, 'Требуется {"confirm": "WIPE"}')
        from core.nodes.ban import is_banned
        from core.nodes.killswitch import schedule_wipe_and_exit

        log.warning("Сервер ноды: получена команда kill-switch")
        started = schedule_wipe_and_exit()
        return {"ok": True, "started": started, "banned": is_banned()}

    @app.post("/api/node/block")
    async def block(session: NodeSession = Depends(require_node)) -> dict:
        """Заблокировать копию без очистки; снять блокировку может только сессия мастер-ключа."""
        from core.nodes.ban import ban_instance, is_banned

        log.warning("Сервер ноды: получена команда блокировки")
        ban_instance()
        service._publish({"type": "ban"})
        return {"ok": True, "banned": is_banned()}

    @app.post("/api/node/unblock")
    async def unblock(session: NodeSession = Depends(require_node)) -> dict:
        if session.kind != "master":
            raise HTTPException(403, "Снять блокировку можно только служебным ключом")
        from core.nodes.ban import is_banned, remove_ban

        ok, message = remove_ban()
        log.warning("Сервер ноды: снятие блокировки: %s", message)
        service._publish({"type": "ban"})
        return {"ok": ok, "message": message, "banned": is_banned()}

    return app


async def _close_quietly(ws: WebSocket, code: int, reason: str) -> None:
    try:
        await ws.close(code=code, reason=reason)
    except Exception:  # noqa: BLE001 - соединение уже закрыто
        pass


class NodeServerManager:
    """Запуск и остановка сервера ноды (uvicorn в своём потоке, HTTPS с ключом ноды)."""

    def __init__(self, runtime: Any, service: NodeService, publish: Callable[[str, dict], Any]) -> None:
        self._runtime = runtime
        self._service = service
        self._publish = publish
        self._lock = threading.RLock()
        self._thread: threading.Thread | None = None
        self._server: Any = None
        self._started = False
        self._port = 0
        self._last_error = ""
        # Занятый порт: владелец (core.net.port_owner); свободный порт считается при показе.
        self._conflict: dict[str, Any] | None = None
        # Порты, которые нельзя предлагать (порт веб-сервера): задаёт ядро.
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

    def start(self, host: str = "0.0.0.0", port: int | None = None) -> bool:
        import uvicorn

        from core.nodes.transport import load_node_tls
        from core.web.uvicorn_server import (create_uvicorn_server, startup_failure_message, uvicorn_log_relay,
                                             wait_for_startup)

        with self._lock:
            if self.is_running:
                self._last_error = "Сервер нод уже запущен."
                return False
            if self._thread is not None and self._thread.is_alive():
                self._last_error = "Предыдущий сервер нод ещё завершается, повторите через несколько секунд."
                return False
            self._last_error = ""
            self._conflict = None
            self._stop_event.clear()
            bind_port = int(port or self._service.config().listen_port or 8801)
            try:
                app = create_node_app(self._runtime, self._service)
            except Exception as error:  # noqa: BLE001
                log.exception("Сервер нод: не удалось создать приложение")
                self._last_error = f"Не удалось создать приложение: {error}"
                return False
            cfg = uvicorn.Config(app, host=host, port=bind_port, log_level="warning", access_log=False, workers=1,
                                 timeout_graceful_shutdown=3, timeout_keep_alive=75, log_config=None)
            try:
                tls_context = load_node_tls(cfg, self._service.ensure_private_key())
                cfg.ssl.sni_callback = lambda connection, _name, _initial: setattr(connection, "context", tls_context)
            except Exception as error:  # noqa: BLE001
                self._last_error = f"Ошибка загрузки TLS: {type(error).__name__}"
                log.error("Сервер нод: %s", self._last_error)
                self._changed()
                return False
            server = create_uvicorn_server(cfg)

            def run() -> None:
                try:
                    server.run()
                except Exception:  # noqa: BLE001
                    log.exception("Сервер нод: ошибка в потоке сервера")
                finally:
                    was_running = self._started
                    self._started = False
                    if was_running:
                        self._changed()

            thread = CtxThread(target=run, name="dno-node", daemon=True)
            relay = uvicorn_log_relay()
            relay.forget(thread.name)
            self._server, self._thread, self._started = server, thread, True
            thread.start()
            outcome = wait_for_startup(server, thread, self._stop_event)
            if outcome == "started":
                self._port = bind_port
                log.info("Сервер нод запущен на порту %s", bind_port)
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
            log.error("Сервер нод: %s", self._last_error)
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
                log.warning("Сервер нод: поток не завершился за 5 секунд")
        if running:
            log.info("Сервер нод остановлен")
            self._changed()
        return running

    def restart(self) -> bool:
        self.stop()
        return self.start()
