"""Просмотр камер и управление записью в браузере без доступа к настройкам камер."""

from __future__ import annotations

import asyncio
import base64
import json
import logging
import threading
import time
from collections.abc import AsyncIterator, Callable
from dataclasses import dataclass, field
from typing import Any, Literal

from fastapi import Depends, FastAPI, HTTPException, Request
from fastapi.responses import StreamingResponse
from pydantic import BaseModel, ConfigDict, Field
from starlette.concurrency import run_in_threadpool

from core.cameras.model import CameraModel
from core.errors import CoreError
from core.services.pools import TrackedThreadPoolExecutor
from core.web.auth import Session

log = logging.getLogger(__name__)

MAX_STREAMS = 16


@dataclass
class Preview:
    """Только последний кадр; медленный браузер не накапливает очередь."""

    camera: CameraModel
    cancel: threading.Event = field(default_factory=threading.Event)
    lock: threading.Lock = field(default_factory=threading.Lock)
    refs: int = 1
    sequence: int = 0
    jpeg: bytes = b""
    state: str = "Подключение…"


def _rtsp_url(camera: CameraModel) -> str:
    try:
        return camera.rtsp_url
    except ValueError:
        return ""


class CameraStreams:
    """Общий ограниченный пул просмотра с одним декодером на камеру."""

    def __init__(self) -> None:
        self._lock = threading.Lock()
        self._entries: dict[str, Preview] = {}
        self._pool = TrackedThreadPoolExecutor(max_workers=MAX_STREAMS, label="Видеостена веба",
                                               thread_name_prefix="web-camera", source="web")
        self._stopping = False

    def acquire(self, camera: CameraModel) -> Preview:
        """Подписать ещё один браузер на существующий поток либо открыть новый."""
        with self._lock:
            if self._stopping:
                raise HTTPException(503, "Видеостена останавливается")
            entry = self._entries.get(camera.identifier)
            if entry is not None:
                if entry.cancel.is_set() or _rtsp_url(entry.camera) != _rtsp_url(camera):
                    raise HTTPException(409, "Поток камеры перезапускается. Повторите просмотр")
                entry.refs += 1
                return entry
            if len(self._entries) >= MAX_STREAMS:
                raise HTTPException(429, f"Одновременно можно просматривать до {MAX_STREAMS} камер")
            entry = Preview(camera)
            self._entries[camera.identifier] = entry
            self._pool.submit(self._decode, entry, metadata={"type": "web_camera_preview", "source": "web"})
            return entry

    def release(self, entry: Preview) -> None:
        """Закрыть RTSP после последнего зрителя; запись камеры это не затрагивает."""
        with self._lock:
            entry.refs -= 1
            if entry.refs <= 0:
                entry.cancel.set()

    def close(self) -> None:
        """Запросить остановку; владельцы контейнеров освободят их в своих потоках."""
        with self._lock:
            self._stopping = True
            for entry in self._entries.values():
                entry.cancel.set()
        self._pool.shutdown(wait=False, cancel_futures=True)

    def _decode(self, entry: Preview) -> None:
        """Декодировать RTSP с переподключением, таймаутами и лимитом площади кадра."""
        from core.media.camera import open_camera
        from core.media.runtime import load_pyav

        try:
            while not entry.cancel.is_set():
                try:
                    with open_camera(entry.camera.rtsp_url, 3) as container:
                        if not container.streams.video:
                            raise ValueError("Нет видеопотока")
                        stream = container.streams.video[0]
                        stream.codec_context.thread_count = 1
                        if stream.width * stream.height > 16_000_000:
                            raise ValueError("Слишком большой кадр")
                        codec = None
                        last = 0.0
                        activity = time.monotonic()
                        for packet in container.demux(stream):
                            if entry.cancel.is_set():
                                return
                            if time.monotonic() - activity > 10:
                                raise TimeoutError("Нет кадров")
                            for frame in packet.decode():
                                if entry.cancel.is_set():
                                    return
                                activity = time.monotonic()
                                if frame.width * frame.height > 16_000_000:
                                    raise ValueError("Слишком большой кадр")
                                if activity - last < 0.125:
                                    continue
                                last = activity
                                scale = min(1.0, 960 / frame.width, 540 / frame.height)
                                width = max(2, int(frame.width * scale) // 2 * 2)
                                height = max(2, int(frame.height * scale) // 2 * 2)
                                frame = frame.reformat(width=width, height=height, format="yuvj420p")
                                if codec is None or codec.width != width or codec.height != height:
                                    codec = load_pyav().CodecContext.create("mjpeg", "w")
                                    codec.width, codec.height, codec.pix_fmt = width, height, "yuvj420p"
                                    codec.thread_count = 1
                                jpeg = b"".join(bytes(value) for value in codec.encode(frame))
                                if len(jpeg) > 4 * 1024 * 1024:
                                    raise ValueError("Слишком большой JPEG")
                                with entry.lock:
                                    entry.jpeg = jpeg
                                    entry.sequence += 1
                                    entry.state = "Прямой эфир"
                        if not entry.cancel.is_set():
                            raise ConnectionError("Камера завершила поток")
                except Exception:  # noqa: BLE001
                    # Ошибка RTSP может включать пароль, поэтому её текст не передаётся.
                    with entry.lock:
                        entry.state = "Нет связи. Повтор подключения…"
                        entry.jpeg = b""
                    entry.cancel.wait(2)
        finally:
            with self._lock:
                if self._entries.get(entry.camera.identifier) is entry:
                    self._entries.pop(entry.camera.identifier, None)


class WallRequest(BaseModel):
    """Все ячейки доски идут через один HTTP-поток браузера."""

    model_config = ConfigDict(extra="forbid", strict=True)
    iids: list[str] = Field(min_length=1, max_length=MAX_STREAMS)


class RecordingCommand(BaseModel):
    """Запись текущей страницы либо общая остановка."""

    model_config = ConfigDict(extra="forbid", strict=True)
    action: Literal["start", "stop_all"]
    iids: list[str] = Field(default_factory=list, max_length=MAX_STREAMS)


def recording_snapshot(service: Any) -> dict[str, Any]:
    """Состояния записи без путей, адресов и учётных данных."""
    with service._lock:
        now = time.time()
        return {
            "ready": not service._shutdown,
            "records": [
                {
                    "iid": iid,
                    "status": record.status,
                    "online": record.online,
                    "active": bool(record.worker or record.intent),
                    "elapsed": max(0, int(now - record.started if record.worker and record.started
                                          else record.elapsed)),
                }
                for iid, record in service.records.items()
                if not record.removed or record.worker or record.intent
            ],
        }


def recording_command(service: Any, action: str, iids: tuple[str, ...]) -> dict[str, Any]:
    """Запустить запись камер страницы или остановить все записи; итог по каждой камере."""
    results: list[dict[str, Any]] = []
    if action == "start":
        with service._lock:
            if any(iid not in service.records or service.records[iid].removed for iid in iids):
                raise ValueError("Камера не найдена в каталоге")
        for iid in dict.fromkeys(iids):
            with service._lock:
                record = service.records.get(iid)
                running = record is not None and bool(record.worker or record.intent)
            try:
                if not running:
                    service.start(iid)
                with service._lock:
                    if service.records[iid].status == "error":
                        raise ValueError("Не удалось начать запись")
                results.append({"iid": iid, "success": True})
            except (ValueError, CoreError) as error:
                results.append({"iid": iid, "success": False, "message": str(getattr(error, "message", error))})
    elif action == "stop_all":
        service.stop_all()
    result = recording_snapshot(service)
    result["results"] = results
    return result


def install_camera_routes(app: FastAPI, runtime: Any, current_session: Callable[..., Session]) -> Callable[[], None]:
    """Подключить просмотр и команды записи камер ядра; возвращает остановку просмотра."""
    streams = CameraStreams()
    # Не больше 32 команд записи в работе и в очереди.
    slots = threading.BoundedSemaphore(32)

    def service() -> Any:
        value = getattr(runtime, "cameras", None)
        if value is None:
            raise HTTPException(503, "Сервис камер недоступен")
        return value

    async def command(action: str, iids: tuple[str, ...] = ()) -> dict[str, Any]:
        recorder = service()
        if action == "state":
            try:
                return await run_in_threadpool(recording_snapshot, recorder)
            except Exception:  # noqa: BLE001
                log.error("Веб: не удалось прочитать состояние записи камер")
                raise HTTPException(503, "Сервис записи недоступен") from None
        if not slots.acquire(blocking=False):
            raise HTTPException(503, "Сервис записи занят или недоступен")
        cancelled = threading.Event()

        def run() -> dict[str, Any]:
            try:
                # Команда, дождавшаяся потока после отказа по сроку, не выполняется.
                if cancelled.is_set():
                    raise TimeoutError
                return recording_command(recorder, action, iids)
            finally:
                slots.release()

        try:
            return await asyncio.wait_for(run_in_threadpool(run), timeout=5)
        except TimeoutError as error:
            cancelled.set()
            raise HTTPException(503, "Нет ответа менеджера записи. Проверьте состояние перед повтором") from error
        except ValueError as error:
            raise HTTPException(400, str(error)) from error
        except Exception:  # noqa: BLE001
            # Исключения мультимедиа могут содержать RTSP-пароли и пути записи.
            log.error("Веб: не удалось выполнить команду записи камер")
            raise HTTPException(503, "Сервис записи недоступен") from None

    @app.get("/api/tools/cameras/state")
    async def recording_state(user: Session = Depends(current_session)) -> dict[str, Any]:
        """Состояния записи без настроек, путей и секретов."""
        return await command("state")

    @app.post("/api/tools/cameras/recording")
    async def record(payload: RecordingCommand, user: Session = Depends(current_session)) -> dict[str, Any]:
        """Записать камеры текущей страницы доски или остановить все записи."""
        if payload.action == "start" and not payload.iids:
            raise HTTPException(400, "На текущей странице нет камер")
        if payload.action == "stop_all" and payload.iids:
            raise HTTPException(400, "Общая остановка не принимает список камер")
        log.info("Веб: камеры, %s (%s), пользователь %s", payload.action, len(payload.iids), user.owner)
        return await command(payload.action, tuple(dict.fromkeys(payload.iids)))

    @app.post("/api/tools/cameras/preview")
    async def wall(payload: WallRequest, request: Request,
                   user: Session = Depends(current_session)) -> StreamingResponse:
        """Подписать до 16 ячеек одним потоком, оставляя соединения для команд и статусов."""
        store = getattr(runtime, "camera_store", None)
        if store is None:
            raise HTTPException(503, "Сервис камер недоступен")
        models = {item.identifier: item for item in await run_in_threadpool(store.cameras)}
        iids = list(dict.fromkeys(payload.iids))
        if set(iids) - models.keys():
            raise HTTPException(404, "Камера не найдена")
        # Камера без найденных учётных данных получает сообщение в своей ячейке, остальные открываются.
        denied = {iid: models[iid].credential_error for iid in iids if models[iid].credential_error}
        entries: list[Preview] = []
        try:
            for iid in iids:
                if iid not in denied:
                    entries.append(streams.acquire(models[iid]))
        except HTTPException:
            for entry in entries:
                streams.release(entry)
            raise

        def state_event(iid: str, message: str) -> str:
            return f"event: state\ndata: {json.dumps({'iid': iid, 'message': message}, ensure_ascii=False)}\n\n"

        async def events() -> AsyncIterator[str]:
            sequences: dict[str, int] = {}
            states: dict[str, str] = {}
            heartbeat = time.monotonic()
            try:
                for iid, message in denied.items():
                    yield state_event(iid, message)
                while not await request.is_disconnected() and not any(entry.cancel.is_set() for entry in entries):
                    for entry in entries:
                        iid = entry.camera.identifier
                        with entry.lock:
                            seq, jpeg, message = entry.sequence, entry.jpeg, entry.state
                        if states.get(iid) != message:
                            states[iid] = message
                            yield state_event(iid, message)
                        if sequences.get(iid) != seq and jpeg:
                            sequences[iid] = seq
                            data = json.dumps({"iid": iid, "jpeg": base64.b64encode(jpeg).decode("ascii")})
                            yield f"event: frame\ndata: {data}\n\n"
                    if time.monotonic() - heartbeat > 15:
                        heartbeat = time.monotonic()
                        yield ": heartbeat\n\n"
                    await asyncio.sleep(0.06)
            finally:
                for entry in entries:
                    streams.release(entry)

        return StreamingResponse(events(), media_type="text/event-stream",
                                 headers={"Cache-Control": "no-store", "X-Accel-Buffering": "no"})

    return streams.close
