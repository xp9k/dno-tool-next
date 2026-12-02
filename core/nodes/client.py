"""Подключения к удалённым нодам (сторона оператора): по потоку на запись ноды.

Поток выполняет рукопожатие, читает дерево хостов и держит поток событий ноды
(`/api/node/stream`). Обрыв - переподключение через 2, 4, 8, 16, 30 с; отозванный
токен - новое рукопожатие.

Хост ноды в API оператора - составной идентификатор `<iid хоста>@<iid ноды>`
(`protocol.hosts.node_host_ref`). Статусы публикуются обычным `status.changed`,
кадры - `thumbnail.frame` клиенту, который на них подписан; подписки окон копятся по
клиентам ядра, ноде уходит их объединение (после переподключения - заново). Карточка
устройства хоста ноды собирается нодой: события `device_info.*` её сборов публикуются
под составным iid, владелец снимка - имя записи ноды.

События ядра: `nodes.state` {iid, online, error, name, version} - доступность ноды;
`nodes.hosts` {iid, revision} - новое дерево (`GET /nodes/hosts`; -1 - нода отключена).
"""

from __future__ import annotations

import asyncio
import json
import logging
import threading
from core.context import CtxThread
import time
from typing import Any, Callable
from urllib.parse import quote

from core.errors import Invalid, NotFound

from protocol.hosts import node_host_ref, split_host_ref
from protocol.models import EventType

log = logging.getLogger(__name__)

STATE_EVENT = "nodes.state"
HOSTS_EVENT = "nodes.hosts"
RETRY_DELAYS = (2, 4, 8, 16, 30)
FINAL_JOB_EVENTS = ("finished", "aborted", "error")
DEVICE_INFO_PREFIX = "device_info."
DEVICE_INFO_FINISHED = "device_info.finished"
# События сбора, пришедшие раньше ответа на запуск: ждут регистрации запроса.
EARLY_EVENT_TTL_SEC = 30.0


def _error_text(response: Any) -> str:
    """Текст ошибки ответа ноды: поле detail или код HTTP."""
    try:
        detail = response.json().get("detail")
    except Exception:  # noqa: BLE001 - ответ не JSON
        detail = ""
    return str(detail or f"HTTP {response.status_code}")


def _find_host(nodes: list[Any], iid: str) -> dict[str, Any] | None:
    for node in nodes:
        if not isinstance(node, dict):
            continue
        if "host" in node and "name" in node:
            if node.get("iid") == iid:
                return node
            continue
        for children in node.values():
            found = _find_host(children if isinstance(children, list) else [], iid)
            if found is not None:
                return found
    return None


class NodeClient:
    def __init__(self, service: Any, iid: str, publish: Callable[[str, dict], Any],
                 on_frame: Callable[[str, dict[str, Any]], None] | None = None,
                 on_online: Callable[[str], None] | None = None,
                 on_device_info: Callable[[str, str, dict[str, Any]], None] | None = None) -> None:
        self._service = service
        self.iid = iid
        self._publish = publish
        self._on_frame = on_frame
        self._on_online = on_online
        self._on_device_info = on_device_info
        self._lock = threading.Lock()
        self._stop = threading.Event()
        self._wake = threading.Event()
        self._ws: Any = None
        self._token = ""
        self._status_iids: set[str] = set()
        self._thumb_iids: set[str] = set()
        self._thumb_width = 256
        # Задания ноды: обработчик событий и последний полученный номер (продолжение после обрыва).
        self._jobs: dict[str, tuple[Callable[[dict[str, Any]], None], int]] = {}
        self.online = False
        self.error = ""
        self.name = ""
        self.version = ""
        self.revision = -1
        self.tree: list[Any] = []
        self.statuses: dict[str, dict[str, Any]] = {}
        self._thread = CtxThread(target=self._run, name=f"node-client-{iid[:8]}", daemon=True)

    # --- Управление ----------------------------------------------------------------

    def start(self) -> None:
        self._thread.start()

    def stop(self) -> None:
        self._stop.set()
        self._wake.set()
        ws = self._ws
        if ws is not None:
            try:
                ws.close()
            except Exception:  # noqa: BLE001 - соединение уже закрыто
                pass

    def join(self, timeout: float = 5.0) -> None:
        if self._thread.is_alive() and self._thread is not threading.current_thread():
            self._thread.join(timeout)

    def view(self) -> dict[str, Any]:
        with self._lock:
            return {"iid": self.iid, "online": self.online, "error": self.error, "name": self.name,
                    "version": self.version, "revision": self.revision, "tree": self.tree}

    def find_host(self, host_iid: str) -> dict[str, Any] | None:
        with self._lock:
            return _find_host(self.tree, host_iid)

    def status_items(self) -> list[dict[str, Any]]:
        with self._lock:
            return [dict(item, iid=node_host_ref(self.iid, item["iid"])) for item in self.statuses.values()]

    def set_status_subscription(self, iids: set[str]) -> None:
        """Набор хостов ноды, статусы которых нужны окнам."""
        with self._lock:
            if iids == self._status_iids:
                return
            self._status_iids = set(iids)
            self.statuses = {iid: entry for iid, entry in self.statuses.items() if iid in iids}
        self._send({"type": "status", "iids": sorted(iids)})

    def set_thumbnail_subscription(self, iids: set[str], width: int) -> None:
        with self._lock:
            if (iids, width) == (self._thumb_iids, self._thumb_width):
                return
            self._thumb_iids, self._thumb_width = set(iids), width
        self._send({"type": "thumbnails", "iids": sorted(iids), "width": width})

    # --- Цикл подключения -------------------------------------------------------------

    def _set_state(self, online: bool, error: str = "") -> None:
        with self._lock:
            changed = (online, error) != (self.online, self.error)
            self.online, self.error = online, error
            lost = [] if online else list(self.statuses)
            if not online:
                self.statuses.clear()
        if changed:
            self._publish(STATE_EVENT, {"iid": self.iid, "online": online, "error": error, "name": self.name,
                                        "version": self.version})
        if lost:
            # Нода недоступна: состояние её хостов неизвестно.
            self._publish(EventType.STATUS_CHANGED, {"items": [
                {"iid": node_host_ref(self.iid, iid), "online": None, "checked_at": None} for iid in lost]})

    def _run(self) -> None:
        attempt = 0
        while not self._stop.is_set():
            try:
                connected = self._session()
            except Exception as error:  # noqa: BLE001 - поток подключения не должен умирать
                log.warning("Нода %s: сбой подключения: %s", self.iid, type(error).__name__)
                self._set_state(False, f"Сбой подключения: {type(error).__name__}")
                connected = False
            if self._stop.is_set():
                break
            attempt = 0 if connected else attempt + 1
            self._wake.wait(RETRY_DELAYS[min(max(attempt - 1, 0), len(RETRY_DELAYS) - 1)])
            self._wake.clear()
        self._set_state(False, "")

    def _session(self) -> bool:
        """Одно подключение до обрыва; True - поток был открыт."""
        from websockets.sync.client import connect

        from core.nodes.transport import node_base_url

        ok, message, info = self._service.handshake(self.iid)
        if not ok:
            self._set_state(False, message)
            return False
        record = self._service.node(self.iid)
        if record is None:
            return False
        with self._lock:
            self._token = info["token"]
            self.name, self.version = info.get("name", ""), info.get("version", "")
        self._refresh_tree()
        context = self._service.trust.context(record.host, record.port, record.pubkey)
        url = node_base_url(record.host, record.port, scheme="wss") + "/api/node/stream"
        with connect(url, ssl=context, additional_headers={"Authorization": f"Node {self._token}"},
                     open_timeout=10, close_timeout=2, max_size=32 * 1024 * 1024) as ws:
            self._ws = ws
            try:
                hello = json.loads(ws.recv(timeout=10))
                if hello.get("type") != "hello":
                    self._set_state(False, "Нода ответила не по протоколу")
                    return False
                self._set_state(True, "")
                with self._lock:
                    status_iids = sorted(self._status_iids)
                    thumbs = (sorted(self._thumb_iids), self._thumb_width)
                    jobs = [(job_id, last) for job_id, (_listener, last) in self._jobs.items()]
                if status_iids:
                    ws.send(json.dumps({"type": "status", "iids": status_iids}))
                if thumbs[0]:
                    ws.send(json.dumps({"type": "thumbnails", "iids": thumbs[0], "width": thumbs[1]}))
                for job_id, last in jobs:
                    ws.send(json.dumps({"type": "job", "job_id": job_id, "since": last}))
                if hello.get("data", {}).get("hosts_revision") != self.revision:
                    self._refresh_tree()
                while not self._stop.is_set():
                    try:
                        text = ws.recv(timeout=15)
                    except TimeoutError:
                        ws.send(json.dumps({"type": "ping"}))
                        continue
                    self._handle(json.loads(text))
            except Exception as error:  # noqa: BLE001 - обрыв потока: переподключение
                if not self._stop.is_set():
                    code = getattr(getattr(error, "rcvd", None), "code", None)
                    self._set_state(False, "Ключ доступа ноды отозван" if code == 4403
                                    else "Соединение с нодой прервано")
            finally:
                self._ws = None
        return True

    def _refresh_tree(self) -> None:
        body = self.request("GET", "/api/node/hosts").json()
        with self._lock:
            changed = body.get("revision") != self.revision
            self.revision = int(body.get("revision", -1))
            self.tree = body.get("tree") or []
        if changed:
            self._publish(HOSTS_EVENT, {"iid": self.iid, "revision": self.revision})

    def _handle(self, message: dict[str, Any]) -> None:
        kind, data = message.get("type"), message.get("data") or {}
        if kind in ("hosts.changed", "resync"):
            self._refresh_tree()
        elif kind == "status.changed":
            came_online = []
            with self._lock:
                items = [item for item in data.get("items", []) if item.get("iid") in self._status_iids]
                for item in items:
                    previous = self.statuses.get(item["iid"], {}).get("online")
                    self.statuses[item["iid"]] = {"iid": item["iid"], "online": item.get("online"),
                                                  "checked_at": item.get("checked_at")}
                    if item.get("online") is True and previous is not True:
                        came_online.append(item["iid"])
            if items:
                self._publish(EventType.STATUS_CHANGED, {"items": [
                    {"iid": node_host_ref(self.iid, item["iid"]), "online": item.get("online"),
                     "checked_at": item.get("checked_at")} for item in items]})
            if self._on_online is not None:
                for iid in came_online:
                    self._on_online(node_host_ref(self.iid, iid))
        elif kind == "thumbnail.frame":
            if self._on_frame is not None and isinstance(data.get("iid"), str):
                self._on_frame(node_host_ref(self.iid, data["iid"]), data)
        elif isinstance(kind, str) and kind.startswith(DEVICE_INFO_PREFIX):
            if self._on_device_info is not None:
                self._on_device_info(self.iid, kind, data)
        elif kind == "job":
            job_id = str(data.get("job_id"))
            with self._lock:
                entry = self._jobs.get(job_id)
                if entry is not None:
                    seq = data.get("seq")
                    if type(seq) is int and seq <= entry[1]:
                        return
                    self._jobs[job_id] = (entry[0], seq if type(seq) is int else entry[1])
                    if data.get("type") in FINAL_JOB_EVENTS:
                        self._jobs.pop(job_id, None)
            if entry is not None:
                entry[0](data)

    def _send(self, message: dict[str, Any]) -> None:
        ws = self._ws
        if ws is None:
            return
        try:
            ws.send(json.dumps(message))
        except Exception:  # noqa: BLE001 - после переподключения подписки отправятся заново
            pass

    # --- Запросы к ноде ------------------------------------------------------------------

    def request(self, method: str, path: str, json_body: Any = None, timeout: float = 30.0) -> Any:
        """Запрос с токеном текущей сессии; отозванный токен - одно новое рукопожатие."""
        record = self._service.node(self.iid)
        if record is None:
            raise RuntimeError("Нода удалена")
        response = None
        for attempt in (1, 2):
            client = self._service.connect(record.host, record.port, record.pubkey, timeout)
            try:
                response = client.request(method, path, json=json_body,
                                          headers={"Authorization": f"Node {self._token}"})
            finally:
                client.close()
            if response.status_code != 401 or attempt == 2:
                return response
            self._renew_token()
        return response

    def _renew_token(self) -> None:
        """Новое рукопожатие вместо истёкшего или отозванного токена."""
        ok, message, info = self._service.handshake(self.iid)
        if not ok:
            raise RuntimeError(message)
        with self._lock:
            self._token = info["token"]

    async def open_tunnel(self, path: str) -> tuple[Any, bytes]:
        """WebSocket-туннель ноды (`core.nodes.tunnel`) и его первое сообщение.

        Отказ ноды до начала потока - `TunnelRefused` с её кодом и причиной; отозванный
        токен - одно новое рукопожатие.
        """
        from websockets.asyncio.client import connect
        from websockets.exceptions import ConnectionClosed

        from core.nodes.transport import node_base_url
        from core.nodes.tunnel import (CLOSE_UNAUTHORIZED, CLOSE_UNAVAILABLE, FIRST_MESSAGE_TIMEOUT_SEC, MAX_MESSAGE,
                                       TunnelRefused)

        record = self._service.node(self.iid)
        if record is None:
            raise TunnelRefused(CLOSE_UNAVAILABLE, "Нода удалена")
        for attempt in (1, 2):
            try:
                context = await asyncio.to_thread(self._service.trust.context, record.host, record.port, record.pubkey)
                ws = await connect(node_base_url(record.host, record.port, scheme="wss") + path, ssl=context,
                                   additional_headers={"Authorization": f"Node {self._token}"}, open_timeout=10,
                                   close_timeout=2, compression=None, max_size=MAX_MESSAGE)
            except Exception as error:  # noqa: BLE001 - сеть, TLS, отказ рукопожатия WebSocket
                raise TunnelRefused(CLOSE_UNAVAILABLE, f"Нода недоступна: {error}") from None
            try:
                first = await asyncio.wait_for(ws.recv(), FIRST_MESSAGE_TIMEOUT_SEC)
            except ConnectionClosed:
                code, reason = ws.close_code, ws.close_reason or ""
                if code == CLOSE_UNAUTHORIZED and attempt == 1:
                    await asyncio.to_thread(self._renew_token)
                    continue
                raise TunnelRefused(code or CLOSE_UNAVAILABLE, reason or "Нода закрыла соединение") from None
            except asyncio.TimeoutError:
                await ws.close()
                raise TunnelRefused(CLOSE_UNAVAILABLE, "Сервер VNC хоста не отвечает") from None
            if not isinstance(first, bytes):
                await ws.close()
                raise TunnelRefused(CLOSE_UNAVAILABLE, "Нода ответила не по протоколу")
            return ws, first
        raise TunnelRefused(CLOSE_UNAUTHORIZED, "Нода не приняла сессию")

    def follow_job(self, job_id: str, listener: Callable[[dict[str, Any]], None]) -> None:
        """События задания ноды в listener (из потока клиента) до итога, с продолжением после обрыва."""
        with self._lock:
            self._jobs[job_id] = (listener, 0)
        self._send({"type": "job", "job_id": job_id, "since": 0})

    def forget_job(self, job_id: str) -> None:
        with self._lock:
            self._jobs.pop(job_id, None)


class NodeClientManager:
    """Клиенты нод по записям: включённые (autoconnect) при показе нод в дереве."""

    def __init__(self, service: Any, publish: Callable[[str, dict], Any],
                 publish_volatile: Callable[[str, dict], Any] | None = None) -> None:
        self._service = service
        self._publish = publish
        self._publish_volatile = publish_volatile or publish
        self._lock = threading.Lock()
        self._clients: dict[str, NodeClient] = {}
        self._signatures: dict[str, tuple] = {}
        # Подписки клиентов ядра: клиент -> нода -> хосты ноды.
        self._status: dict[str, dict[str, set[str]]] = {}
        self._thumbs: dict[str, tuple[dict[str, set[str]], int]] = {}
        # Клиенты ядра, у которых ноды показаны (переключатель «Ноды»): без них подключений нет.
        self._visible: set[str] = set()
        self._stopped = False
        # Хост ноды стал доступен (запрос сведений при пинге): задаёт ядро.
        self.on_host_online: Callable[[str], None] | None = None
        # Сборы карточки устройства: request_id -> (нода, клиент ядра, составной iid).
        self._device_requests: dict[str, tuple[str, str, str]] = {}
        self._early_device_events: dict[str, list[tuple[float, str, dict[str, Any]]]] = {}
        # Готовый снимок карточки хоста ноды (кэш для сравнения): задаёт ядро.
        self.on_device_snapshot: Callable[[str, dict[str, Any]], None] | None = None

    def sync(self) -> None:
        """Согласовать клиентов с записями: новые запускаются, удалённые и изменённые - пересоздаются."""
        config = self._service.config()
        with self._lock:
            visible = bool(self._visible)
        wanted = {record.iid: (record.host, record.port, record.pubkey, record.secret)
                  for record in config.nodes if record.autoconnect and config.show_in_tree and visible}
        start: list[NodeClient] = []
        stop: list[NodeClient] = []
        with self._lock:
            if self._stopped:
                return
            for iid in list(self._clients):
                if self._signatures.get(iid) != wanted.get(iid):
                    stop.append(self._clients.pop(iid))
                    self._signatures.pop(iid, None)
            for iid, signature in wanted.items():
                if iid not in self._clients:
                    client = NodeClient(self._service, iid, self._publish, self._frame, self._host_online,
                                        on_device_info=self._device_info_event)
                    self._clients[iid] = client
                    self._signatures[iid] = signature
                    client.set_status_subscription(self._union_status(iid))
                    thumbs, width = self._union_thumbs(iid)
                    client.set_thumbnail_subscription(thumbs, width)
                    start.append(client)
        for client in stop:
            client.stop()
            self._publish(HOSTS_EVENT, {"iid": client.iid, "revision": -1})
        for client in start:
            client.start()

    def stop(self) -> None:
        with self._lock:
            self._stopped = True
            clients = list(self._clients.values())
            self._clients.clear()
        for client in clients:
            client.stop()
        for client in clients:
            client.join(2)

    def client(self, iid: str) -> NodeClient | None:
        with self._lock:
            return self._clients.get(iid)

    def resolve(self, ref: str) -> tuple[NodeClient | None, str, dict[str, Any] | None]:
        """(клиент ноды, iid хоста на ноде, хост из дерева) по составному идентификатору."""
        node, host_iid = split_host_ref(ref)
        client = self.client(node) if node else None
        return client, host_iid, client.find_host(host_iid) if client is not None else None

    def views(self) -> list[dict[str, Any]]:
        with self._lock:
            clients = list(self._clients.values())
        return [client.view() for client in clients]

    def status_items(self) -> list[dict[str, Any]]:
        with self._lock:
            clients = list(self._clients.values())
        return [item for client in clients for item in client.status_items()]

    # --- Подписки окон -----------------------------------------------------------------

    @staticmethod
    def group(refs: list[str]) -> dict[str, set[str]]:
        """Составные идентификаторы по нодам; локальные iid пропускаются."""
        grouped: dict[str, set[str]] = {}
        for ref in refs:
            node, host_iid = split_host_ref(ref)
            if node:
                grouped.setdefault(node, set()).add(host_iid)
        return grouped

    def _union_status(self, node_iid: str) -> set[str]:
        return set().union(*(nodes.get(node_iid, set()) for nodes in self._status.values()))

    def _union_thumbs(self, node_iid: str) -> tuple[set[str], int]:
        iids: set[str] = set()
        width = 0
        for nodes, client_width in self._thumbs.values():
            if nodes.get(node_iid):
                iids |= nodes[node_iid]
                width = max(width, client_width)
        return iids, width or 256

    def set_status_subscription(self, client_id: str, refs: list[str]) -> int:
        """Заменить набор хостов нод клиента (локальные iid пропускаются); вернуть число хостов нод."""
        grouped = self.group(refs)
        with self._lock:
            touched = set(grouped) | set(self._status.get(client_id, {}))
            self._status[client_id] = grouped
            updates = [(self._clients.get(node), self._union_status(node)) for node in touched]
        for client, wanted in updates:
            if client is not None:
                client.set_status_subscription(wanted)
        return sum(len(iids) for iids in grouped.values())

    def set_thumbnail_subscription(self, client_id: str, refs: list[str], width: int) -> int:
        grouped = self.group(refs)
        with self._lock:
            touched = set(grouped) | set(self._thumbs.get(client_id, ({}, 0))[0])
            self._thumbs[client_id] = (grouped, width)
            updates = [(self._clients.get(node), *self._union_thumbs(node)) for node in touched]
        for client, iids, union_width in updates:
            if client is not None:
                client.set_thumbnail_subscription(iids, union_width)
        return sum(len(iids) for iids in grouped.values())

    def set_visible(self, client_id: str, visible: bool) -> None:
        """Ноды показаны в окне клиента (переключатель «Ноды»); скрыты у всех - подключения закрываются."""
        with self._lock:
            if visible:
                self._visible.add(client_id)
            else:
                self._visible.discard(client_id)
        self.sync()

    def drop_client(self, client_id: str) -> None:
        """Поток событий клиента ядра закрыт: его подписки на хосты нод снимаются."""
        with self._lock:
            was_visible = client_id in self._visible
            self._visible.discard(client_id)
            touched = set(self._status.pop(client_id, {})) | set(self._thumbs.pop(client_id, ({}, 0))[0])
            updates = [(self._clients.get(node), self._union_status(node), *self._union_thumbs(node))
                       for node in touched]
        for client, statuses, thumbs, width in updates:
            if client is not None:
                client.set_status_subscription(statuses)
                client.set_thumbnail_subscription(thumbs, width)
        with self._lock:
            requests = [rid for rid, entry in self._device_requests.items() if entry[1] == client_id]
        for request_id in requests:
            self.device_info_release(request_id, client_id)
        if was_visible:
            self.sync()

    def _frame(self, ref: str, data: dict[str, Any]) -> None:
        """Кадр хоста ноды - каждому клиенту ядра, подписанному на этот хост."""
        node, host_iid = split_host_ref(ref)
        with self._lock:
            receivers = [client_id for client_id, (nodes, _width) in self._thumbs.items()
                         if host_iid in nodes.get(node or "", set())]
        frame = {key: data.get(key) for key in ("status", "backend", "error_code", "mime", "data")}
        for client_id in receivers:
            self._publish_volatile(EventType.THUMBNAIL_FRAME, {**frame, "client_id": client_id, "iid": ref})

    def _host_online(self, ref: str) -> None:
        if self.on_host_online is not None:
            try:
                self.on_host_online(ref)
            except Exception:  # noqa: BLE001
                log.debug("Ноды: ошибка обработчика доступности хоста", exc_info=True)

    # --- Карточка устройства ---------------------------------------------------------

    def _title(self, node_iid: str) -> str:
        record = self._service.node(node_iid)
        return (record.name or record.host) if record is not None else node_iid

    def _owned(self, snapshot: Any, node_iid: str) -> Any:
        """Снимок с владельцем - именем записи ноды (у ноды он «Локальный экземпляр»)."""
        return {**snapshot, "owner": self._title(node_iid)} if isinstance(snapshot, dict) else snapshot

    def _resolve_connected(self, ref: str) -> tuple[NodeClient, str]:
        client, host_iid, host = self.resolve(ref)
        if client is None or host is None:
            raise NotFound("Хост ноды не найден или нода не подключена")
        return client, host_iid

    # --- Окно VNC ---------------------------------------------------------------------

    def vnc_params(self, ref: str) -> dict[str, Any]:
        """Подключение окна VNC к хосту ноды: адрес и порт на стороне ноды, пароль, признак туннеля."""
        client, host_iid = self._resolve_connected(ref)
        try:
            response = client.request("GET", f"/api/node/vnc/{quote(host_iid, safe='')}/params", timeout=15)
        except Exception as error:  # noqa: BLE001 - нода недоступна
            raise Invalid(f"Нода недоступна: {error}") from None
        if response.status_code != 200:
            raise Invalid(_error_text(response))
        data = response.json()
        return {"iid": ref, "name": str(data.get("name") or ""), "host": str(data.get("host") or ""),
                "port": data.get("port"), "password": str(data.get("password") or ""), "tunnel": True,
                "node": self._title(client.iid)}

    def vnc_screens(self, ref: str, width: int, height: int) -> dict[str, Any]:
        """Мониторы хоста ноды (определяет нода по SSH); сбой - пустой список."""
        client, host_iid = self._resolve_connected(ref)
        try:
            response = client.request("POST", f"/api/node/vnc/{quote(host_iid, safe='')}/screens",
                                      {"width": width, "height": height}, timeout=60)
        except Exception as error:  # noqa: BLE001 - нода недоступна
            log.debug("Нода %s: мониторы хоста: %s", client.iid, error)
            return {"screens": []}
        return response.json() if response.status_code == 200 else {"screens": []}

    def vnc_action(self, ref: str, feature: str, args: dict[str, Any]) -> dict[str, Any]:
        """Смена пароля или перезапуск сервера VNC хоста ноды: {"ok", "error"}."""
        client, host_iid = self._resolve_connected(ref)
        try:
            response = client.request("POST", "/api/node/veyon", {"iid": host_iid, "feature": feature, "args": args},
                                      timeout=120)
        except Exception as error:  # noqa: BLE001 - нода недоступна
            return {"ok": False, "error": f"Нода недоступна: {error}", "detail": ""}
        if response.status_code != 200:
            return {"ok": False, "error": _error_text(response), "detail": ""}
        data = response.json()
        return {"ok": bool(data.get("ok")), "error": str(data.get("error") or ""), "detail": ""}

    async def open_vnc_tunnel(self, ref: str) -> tuple[Any, bytes]:
        """Туннель потока RFB к серверу VNC хоста ноды и первое сообщение сервера."""
        client, host_iid = self._resolve_connected(ref)
        return await client.open_tunnel(f"/api/node/vnc/{quote(host_iid, safe='')}/tunnel")

    def device_info_cached(self, ref: str) -> dict[str, Any]:
        client, host_iid = self._resolve_connected(ref)
        try:
            response = client.request("GET", f"/api/node/device-info/{quote(host_iid, safe='')}", timeout=15)
        except Exception as error:  # noqa: BLE001 - нода недоступна
            raise Invalid(f"Нода недоступна: {error}") from None
        if response.status_code != 200:
            raise Invalid(_error_text(response))
        body = response.json()
        body["snapshot"] = self._owned(body.get("snapshot"), client.iid)
        return body

    def device_info_start(self, client_id: str, ref: str, profile: str, names: list[str] | None) -> dict[str, Any]:
        """Сбор карточки на ноде; ход и итог - события `device_info.*` с составным iid."""
        client, host_iid = self._resolve_connected(ref)
        try:
            response = client.request("POST", f"/api/node/device-info/{quote(host_iid, safe='')}",
                                      {"profile": profile, "names": names}, timeout=15)
        except Exception as error:  # noqa: BLE001
            raise Invalid(f"Нода недоступна: {error}") from None
        if response.status_code != 200:
            raise Invalid(_error_text(response))
        body = response.json()
        request_id = str(body.get("request_id") or "")
        with self._lock:
            self._device_requests[request_id] = (client.iid, client_id, ref)
            early = self._early_device_events.pop(request_id, [])
        body["snapshot"] = self._owned(body.get("snapshot"), client.iid)
        for _at, kind, data in early:
            self._device_info_event(client.iid, kind, data)
        return body

    def device_info_release(self, request_id: str, client_id: str) -> bool:
        with self._lock:
            entry = self._device_requests.get(request_id)
            if entry is None or entry[1] != client_id:
                return False
            self._device_requests.pop(request_id, None)
            client = self._clients.get(entry[0])
        if client is not None:
            try:
                client.request("POST", f"/api/node/device-info/{quote(request_id, safe='')}/release", {}, timeout=10)
            except Exception:  # noqa: BLE001 - нода недоступна: сбор там закончится сам
                log.debug("Ноды: отказ от сбора карточки %s не доставлен", request_id, exc_info=True)
        return True

    def _device_info_event(self, node_iid: str, kind: str, data: dict[str, Any]) -> None:
        request_id = data.get("request_id")
        with self._lock:
            entry = self._device_requests.get(request_id) if isinstance(request_id, str) else None
            if entry is None:
                # Ответ на запуск ещё в пути: событие подождёт его.
                if isinstance(request_id, str):
                    now = time.monotonic()
                    for key in [k for k, items in self._early_device_events.items()
                                if items and now - items[0][0] > EARLY_EVENT_TTL_SEC]:
                        self._early_device_events.pop(key, None)
                    self._early_device_events.setdefault(request_id, []).append((now, kind, data))
                return
            if entry[0] != node_iid:
                return
            if kind == DEVICE_INFO_FINISHED:
                self._device_requests.pop(request_id, None)
        payload = {**data, "iid": entry[2]}
        if "snapshot" in payload:
            payload["snapshot"] = self._owned(payload["snapshot"], node_iid)
        self._publish(kind, payload)
        if kind == DEVICE_INFO_FINISHED and self.on_device_snapshot is not None:
            try:
                self.on_device_snapshot(entry[2], payload["snapshot"])
            except Exception:  # noqa: BLE001
                log.debug("Ноды: снимок карточки не сохранён", exc_info=True)
