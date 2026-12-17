"""Запись камер ЕЦХД в ядре: менеджер записей, опрос, потоки записи, проверка камеры.

Записью владеет ядро: она идёт, пока работает ядро, независимо от окон клиента.
Состояние на диск не сохраняется. Ход - событие `cameras.state` (не чаще раза в
секунду и при смене состояния), сообщения - `cameras.message`, проверка камеры -
`cameras.probe` {client_id, iid, ok, message}, поиск путей RTSP - `cameras.discover` на
камеру и `cameras.discover_done` в конце.
"""

from __future__ import annotations

import logging
import math
import os
import shutil
import socket
import threading
from core.context import CtxThread
import time
from collections import deque
from concurrent.futures import FIRST_COMPLETED, wait
from dataclasses import dataclass
from hashlib import sha256
from pathlib import Path
from typing import Any, Callable
from uuid import uuid4

from core.cameras.config import CameraConfig
from core.cameras.model import CameraModel, redact_camera_text
from core.errors import Invalid, NotFound
from core.session_user import SessionUser, adopt, as_user, home_of, new_dir_mode, new_file_mode

log = logging.getLogger(__name__)

_HISTORY_LIMIT = 10000
STATE_EVENT = "cameras.state"
MESSAGE_EVENT = "cameras.message"
PROBE_EVENT = "cameras.probe"
DISCOVER_EVENT = "cameras.discover"
DISCOVER_DONE_EVENT = "cameras.discover_done"
# Камер, которые ищутся одновременно (у каждой пути перебираются по очереди).
DISCOVER_PARALLEL = 8


def recording_file_identity(path: str | Path | None) -> dict[str, int] | None:
    """Признаки обычного файла (без перехода по ссылке): чужой файл не удаляется вместо своего."""
    import stat

    if path is None:
        return None
    try:
        info = Path(path).stat(follow_symlinks=False)
    except OSError:
        return None
    if not stat.S_ISREG(info.st_mode):
        return None
    return {"device": info.st_dev, "inode": info.st_ino, "size": info.st_size, "modified_ns": info.st_mtime_ns}


class ReservationLock:
    """Блокировка имени файла записи в формате QLockFile (PID, программа, хост).

    Совместима с блокировками записи другого экземпляра программы на той же машине:
    файл создаётся без замены, блокировка умершего процесса считается устаревшей.
    """

    def __init__(self, path: Path, owner: SessionUser | None = None) -> None:
        self.path = path
        self.owner = owner
        self._held = False

    def try_lock(self) -> bool:
        from core.dno_tool_lock import _pid_alive

        for _attempt in range(2):
            try:
                fd = os.open(self.path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, new_file_mode())
            except FileExistsError:
                try:
                    pid = int(self.path.read_text(encoding="utf-8", errors="replace").splitlines()[0])
                except (OSError, ValueError, IndexError):
                    return False
                if _pid_alive(pid):
                    return False
                try:
                    self.path.unlink()
                except OSError:
                    return False
                continue
            with os.fdopen(fd, "w", encoding="utf-8") as stream:
                stream.write(f"{os.getpid()}\ndno-core\n{socket.gethostname()}\n")
            adopt(self.path, self.owner)
            self._held = True
            return True
        return False

    def unlock(self) -> None:
        if self._held:
            self._held = False
            try:
                self.path.unlink()
            except OSError:
                pass


@dataclass
class Recording:
    """Состояние одной камеры и намерение продолжать запись."""

    camera: CameraModel
    worker: "RecordWorker | None" = None
    intent: bool = False
    status: str = "idle"
    online: bool = False
    failures: int = 0
    retries: int = 0
    retry_at: float = 0.0
    started: float = 0.0
    limit_started: float = 0.0
    deadline: float = 0.0
    path: str = ""
    size: int = 0
    error: str = ""
    removed: bool = False
    segment_started: float = 0.0
    elapsed: float = 0.0
    stopping: bool = False
    # Пользователь, запустивший запись: файлы и каталоги создаются от его имени (ядро от root).
    owner: SessionUser | None = None


class RecordWorker:
    """Сеанс PyAV в своём потоке; извне разрешены только отмена и смена файла."""

    # Подпись записи в журнале ядра.
    log_label = "Запись камеры"

    def __init__(self, camera_id: str, source: str, output: str, policy: CameraConfig | None,
                 secrets: tuple[str, ...], on_started: Callable[["RecordWorker"], None],
                 on_progress: Callable[["RecordWorker", int], None],
                 on_finished: Callable[["RecordWorker"], None], owner: SessionUser | None = None,
                 thread_name: str = "camera-record") -> None:
        self.camera_id, self._source, self._output = camera_id, source, output
        self.owner = owner
        self.policy = policy
        self._secrets = secrets
        self._on_started, self._on_progress, self._on_finished = on_started, on_progress, on_finished
        self._manual_stop = False
        self._cancel = threading.Event()
        self._running = threading.Event()
        self.reason = ""
        self.permanent = False
        self.rotate = False
        self.session_id = uuid4().hex
        self._last_position = -1.0
        self._last_media_at = 0.0
        self._last_report = 0.0
        self._started_at = 0.0
        self.thread = CtxThread(target=self._run, name=f"{thread_name}-{camera_id[:8]}", daemon=True)

    @property
    def is_running(self) -> bool:
        return self._running.is_set()

    @property
    def output_file(self) -> str:
        return self._output

    def start(self) -> None:
        self.thread.start()

    def stop(self) -> None:
        self._manual_stop = True
        self._cancel.set()

    def request_rotation(self) -> None:
        self.rotate = True
        self._cancel.set()

    def _fail(self, message: str, permanent: bool) -> None:
        self.reason = redact_camera_text(message, self._secrets)
        self.permanent = permanent

    def _reserve_output(self) -> tuple[Path, ReservationLock]:
        """Свободное имя, удерживаемое между потоками и процессами."""
        original = Path(self.output_file)
        for number in range(10000):
            if self._cancel.is_set():
                raise InterruptedError
            target = original if number == 0 else original.with_name(f"{original.stem}_{number}{original.suffix}")
            if target.exists() or target.is_symlink():
                continue
            token = sha256(os.path.normcase(target.name).encode("utf-8")).hexdigest()
            lock = ReservationLock(target.with_name(f".dno-recording-{token}.lock"), self.owner)
            if not lock.try_lock():
                continue
            if target.exists() or target.is_symlink():
                lock.unlock()
                continue
            self._output = str(target)
            return target, lock
        raise OSError("Не удалось подобрать свободное имя файла записи")

    def _advance(self, progress: Any) -> None:
        now = time.monotonic()
        if progress.media_time > self._last_position:
            self._last_position, self._last_media_at = progress.media_time, now
        policy = self.policy
        if now - self._last_report >= 1:
            if self._last_position >= 0:
                self._on_progress(self, progress.bytes_written)
            self._last_report = now
            if policy:
                if (policy.emergency_free_gb
                        and shutil.disk_usage(Path(self._output).parent).free < policy.emergency_free_gb * 1024**3):
                    self._fail("Запись остановлена: критически мало места на диске", True)
                    self._cancel.set()
                elif now - self._last_media_at > policy.stale_timeout:
                    self._fail("Поток не продвигается по медиавремени", False)
                    self._cancel.set()
                elif ((policy.segment_minutes and now - self._started_at >= policy.segment_minutes * 60)
                      or (policy.segment_mb and progress.bytes_written >= policy.segment_mb * 1024**2)):
                    self.request_rotation()

    def _prepare_media(self) -> bool:
        """Медиабиблиотеки загружаются до смены прав потока: от имени пользователя их каталог закрыт."""
        from core.media.service import get_media_service

        service = get_media_service()
        try:
            service.preload()
        except Exception as error:  # noqa: BLE001 - причина остаётся в записи камеры
            self._fail(service.error(error, "record").message, True)
            return False
        return True

    def _run(self) -> None:
        try:
            if self._prepare_media():
                with as_user(self.owner):
                    self._record()
        finally:
            # Журнал ядра принадлежит ядру: пишется уже не от имени пользователя.
            if self.reason:
                log.error("%s %s: %s", self.log_label, self.camera_id, self.reason)
            self._on_finished(self)

    def _make_directories(self, directory: Path) -> None:
        """Создать каталог записи; новые каталоги принадлежат пользователю сеанса и открыты на чтение (0755)."""
        created: list[Path] = []
        probe = directory
        while not probe.exists() and probe != probe.parent:
            created.append(probe)
            probe = probe.parent
        directory.mkdir(parents=True, exist_ok=True)
        mode = new_dir_mode()
        for path in reversed(created):
            try:
                os.chmod(path, mode)  # mkdir применяет umask ядра (служба: 0077), а запись должна читаться
            except OSError:
                pass  # файловая система без прав Unix: режим задаёт монтирование
            adopt(path, self.owner)

    def _create_file(self, target: Path) -> Any:
        """Новый файл записи: владелец - пользователь сеанса, права 0644 независимо от umask ядра."""
        mode = new_file_mode()
        output = open(target, "xb", opener=lambda path, flags: os.open(path, flags, mode))
        try:
            if hasattr(os, "fchmod"):
                os.fchmod(output.fileno(), mode)
        except OSError:
            pass
        adopt(target, self.owner)
        return output

    def _record(self) -> None:
        from core.media.service import get_media_service
        from core.media.types import OperationContext

        output_lock = None
        empty_identity = None
        service = get_media_service()
        try:
            context = OperationContext(cancelled=self._cancel, progress=self._advance)
            context.check()
            service.capabilities()
            target = Path(self._output)
            try:
                self._make_directories(target.parent)
            except OSError as error:
                # Причина (права, нет места, путь занят файлом) нужна, чтобы исправить настройку;
                # текст ошибки ОС путь и так содержит, поэтому берётся только описание.
                reason = error.strerror or type(error).__name__
                raise OSError(f"Не удалось создать каталог записи {target.parent}: {reason}") from None
            if (self.policy and self.policy.min_free_gb
                    and shutil.disk_usage(target.parent).free < self.policy.min_free_gb * 1024**3):
                raise OSError("Недостаточно свободного места для старта записи")
            target, output_lock = self._reserve_output()
            context.check()
            self._started_at = self._last_media_at = time.monotonic()
            self._running.set()
            # Эксклюзивное создание сохраняет появившийся чужой файл.
            with self._create_file(target) as output:
                empty_identity = recording_file_identity(target)
                self._on_started(self)
                self._capture(service, output, context)
            if not self._manual_stop and not self.rotate and not self.reason:
                self._fail("Поток завершён", False)
        except InterruptedError:
            pass
        except Exception as error:  # noqa: BLE001 - причина остаётся в записи камеры
            detail = service.error(error, "record")
            self._fail(detail.message, not self._running.is_set() or detail.category in ("auth", "disk")
                       or isinstance(error, (ValueError, FileExistsError, PermissionError)))
        finally:
            self._running.clear()
            # Отмена до первого пакета не оставляет пустую запись; чужой файл не трогается.
            if empty_identity is not None and self._last_position < 0:
                try:
                    if recording_file_identity(self.output_file) == empty_identity:
                        Path(self.output_file).unlink()
                except OSError:
                    log.warning("Не удалось убрать пустую запись %s", self.camera_id)
            if output_lock is not None:
                output_lock.unlock()

    def _capture(self, service: Any, output: Any, context: Any) -> None:
        """Приём источника в открытый файл до отмены или конца потока."""
        from core.media.types import RecordOptions

        service.record_camera(self._source, output, context, self.policy.network_timeout if self.policy else 10,
                              RecordOptions.from_policy(self.policy))


class CameraRecordingService:
    """Единственный владелец потоков записи и состояния камер."""

    def __init__(self, store: Any, publish: Callable[[str, dict], Any], prober: Callable[[], Any]) -> None:
        self._store = store
        self._publish = publish
        self._prober = prober
        self._lock = threading.RLock()
        self.records: dict[str, Recording] = {}
        self.policy = CameraConfig()
        self._history: deque[dict] = deque(maxlen=_HISTORY_LIMIT)
        self._generation = 0
        self._next_ping = 0.0
        self._pinging = False
        self._shutdown = False
        self._dirty = True
        self._last_publish = 0.0
        # Последнее опубликованное состояние: без изменений событие не отправляется.
        self._last_state: dict[str, Any] = {"records": [], "notice": ""}
        self._stop_event = threading.Event()
        self._probes: dict[str, threading.Event] = {}
        self.reload()
        self._ticker = CtxThread(target=self._tick_loop, name="cameras-tick", daemon=True)
        self._ticker.start()

    # --- Согласование с настройками ---------------------------------------------------
    def reload(self) -> None:
        """Согласовать новые модели, сохранив активные и удаляемые записи."""
        policy = self._store.settings()
        models = {camera.identifier: camera for camera in self._store.cameras(policy)}
        with self._lock:
            self.policy = policy
            for iid, record in list(self.records.items()):
                if iid in models:
                    previous = record.camera
                    record.camera = models[iid]
                    record.removed = False
                    record.deadline = (
                        time.monotonic() + max(0, policy.max_record_hours * 3600
                                               - max(0, time.time() - record.limit_started))
                        if policy.max_record_hours and record.limit_started else 0)
                    if record.worker:
                        record.worker.policy = policy
                        fields = ("ip_address", "login", "password", "credential_error", "output_path", "path_mask",
                                  "file_mask")
                        if any(getattr(previous, key) != getattr(record.camera, key) for key in fields) and record.intent:
                            record.worker.request_rotation()
                            record.status = "stopping"
                elif record.worker or record.intent:
                    record.removed = True
                    self._stop_locked(iid)
                else:
                    del self.records[iid]
            for iid, camera in models.items():
                if iid not in self.records:
                    self.records[iid] = Recording(camera)
            self._next_ping = 0
            self._generation += 1
            self._changed()

    def _changed(self) -> None:
        self._dirty = True

    # --- Запуск и остановка -------------------------------------------------------------
    def start(self, iid: str, owner: SessionUser | None = None) -> None:
        with self._lock:
            if self._shutdown:
                raise Invalid("Ядро завершает работу")
            record = self.records.get(iid)
            if record is None or record.removed:
                raise NotFound("Камера не найдена")
            if record.worker or record.intent:
                raise Invalid("Запись уже запущена или ожидает подключения")
            active = sum(bool(r.worker or r.intent) for r in self.records.values())
            if active >= self.policy.max_simultaneous:
                raise Invalid("Достигнут лимит одновременных записей")
            if record.camera.credential_error:
                raise Invalid(record.camera.credential_error)
            if not record.online:
                raise Invalid("Камера недоступна")
            record.intent = True
            record.limit_started = time.time()
            record.deadline = (time.monotonic() + self.policy.max_record_hours * 3600
                               if self.policy.max_record_hours else 0)
            record.retries = 0
            record.owner = owner
            self._launch(iid)

    def _launch(self, iid: str) -> None:
        record = self.records.get(iid)
        if not record or self._shutdown or not record.intent or record.worker or record.removed:
            return
        if record.camera.credential_error:
            record.intent = False
            record.status, record.error = "error", record.camera.credential_error
            self._changed()
            return
        try:
            output = record.camera.record_file(home_of(record.owner) if record.owner else None)
            source = record.camera.rtsp_url
        except (ValueError, OSError):
            record.intent = False
            record.status, record.error = "error", "Некорректный путь или шаблон записи"
            self._changed()
            return
        worker = RecordWorker(iid, source, output, self.policy, (record.camera.login, record.camera.password),
                              self._worker_started, self._worker_progress, self._worker_finished, record.owner)
        record.worker = worker
        record.stopping = False
        record.status, record.error = "starting", ""
        record.path, record.size = output, 0
        record.elapsed = 0
        record.segment_started = time.monotonic()
        record.started = time.time()
        worker.start()
        self._changed()

    def _worker_started(self, worker: RecordWorker) -> None:
        with self._lock:
            record = self.records.get(worker.camera_id)
            if record and record.worker is worker:
                record.path = worker.output_file or record.path
                self._changed()

    def _worker_progress(self, worker: RecordWorker, size: int) -> None:
        with self._lock:
            record = self.records.get(worker.camera_id)
            if record and record.worker is worker:
                record.path = worker.output_file or record.path
                record.size = size
                if record.status != "stopping":
                    record.status = "recording"
                record.retries = 0
                self._changed()

    def _worker_finished(self, worker: RecordWorker) -> None:
        with self._lock:
            iid = worker.camera_id
            record = self.records.get(iid)
            if record is None or record.worker is not worker:
                return
            if worker.output_file:
                record.path = worker.output_file
            if record.path:
                self._history.append({"file": record.path, "camera_iid": iid, "caption": record.camera.caption,
                                      "started": record.started})
            record.worker = None
            record.stopping = False
            record.elapsed = max(0, time.time() - record.started) if record.started else 0
            if record.removed:
                del self.records[iid]
                self._changed()
                return
            record.error = worker.reason
            if worker.permanent:
                record.intent = False
            if not record.intent or self._shutdown:
                record.status = "error" if record.error else "idle"
            else:
                record.status = "reconnecting"
                delay = 0 if worker.rotate else min(self.policy.retry_max, 3 * 2 ** min(record.retries, 8))
                record.retries = 0 if worker.rotate else record.retries + 1
                record.retry_at = time.monotonic() + delay
            self._changed()

    def stop(self, iid: str) -> None:
        with self._lock:
            self._stop_locked(iid)

    def _stop_locked(self, iid: str) -> None:
        record = self.records.get(iid)
        if not record:
            return
        record.intent = False
        record.retry_at = 0
        if record.worker:
            record.status = "stopping"
            record.stopping = True
            record.worker.stop()
        else:
            record.status = "idle"
            if record.removed:
                del self.records[iid]
        self._changed()

    def stop_all(self) -> None:
        with self._lock:
            for iid in list(self.records):
                self._stop_locked(iid)

    # --- Опрос и такт ---------------------------------------------------------------------
    def _ping_round(self, cameras: list[CameraModel], generation: int, timeout: float, workers: int) -> None:
        prober = self._prober()
        try:
            if prober is None:
                return
            waiting = deque(cameras)
            pending: dict[Any, CameraModel] = {}
            while (waiting or pending) and not self._stop_event.is_set():
                while waiting and len(pending) < max(1, workers):
                    camera = waiting.popleft()
                    try:
                        host, port = camera.rtsp_host, camera.rtsp_port
                    except ValueError:
                        self._ping_result(camera.identifier, False, generation)
                        continue
                    pending[prober.probe(host, port, timeout, metadata={"host": host, "type": "camera_ping"})] = camera
                if not pending:
                    continue
                done, _ = wait(pending, timeout=0.1, return_when=FIRST_COMPLETED)
                for future in done:
                    camera = pending.pop(future)
                    self._ping_result(camera.identifier, bool(future.result()), generation)
            for future in pending:
                future.cancel()
        finally:
            with self._lock:
                self._pinging = False

    def _ping_result(self, iid: str, online: bool, generation: int) -> None:
        with self._lock:
            record = self.records.get(iid)
            if self._shutdown or not record or record.removed or generation != self._generation:
                return
            record.failures = 0 if online else record.failures + 1
            if online or record.failures >= self.policy.offline_failures:
                if record.online != online:
                    record.online = online
                    self._changed()

    def _tick(self) -> None:
        now = time.monotonic()
        with self._lock:
            if self._shutdown:
                return
            for iid, record in list(self.records.items()):
                if self.policy.max_record_hours and record.intent:
                    elapsed = max(0, time.time() - record.limit_started)
                    if not record.deadline:
                        record.deadline = now + max(0, self.policy.max_record_hours * 3600 - elapsed)
                    if now >= record.deadline:
                        self._stop_locked(iid)
                        record.error = "Достигнут лимит длительности записи"
                elif not self.policy.max_record_hours:
                    record.deadline = 0
                if record.intent and not record.worker and record.retry_at <= now and record.online:
                    self._launch(iid)
            if not self._pinging and now >= self._next_ping:
                self._pinging = True
                self._next_ping = now + self.policy.ping_interval
                cameras = [r.camera for r in self.records.values() if not r.removed]
                CtxThread(target=self._ping_round, name="cameras-ping", daemon=True,
                                 args=(cameras, self._generation, self.policy.timeout, self.policy.ping_workers)).start()
            # Время записи меняется каждую секунду: вид публикуется раз в такт, пока идёт запись.
            if any(r.worker for r in self.records.values()):
                self._dirty = True

    def _tick_loop(self) -> None:
        while not self._stop_event.wait(0.25):
            try:
                if time.monotonic() - self._last_publish >= 1.0:
                    self._tick()
                self._flush_state()
            except Exception:  # noqa: BLE001 - такт не должен останавливаться
                log.exception("Камеры: ошибка такта")

    def _flush_state(self, force: bool = False) -> None:
        with self._lock:
            if not self._dirty and not force:
                return
            if not force and time.monotonic() - self._last_publish < 0.25:
                return
            self._dirty = False
            self._last_publish = time.monotonic()
            state = self.state()
            if state == self._last_state and not force:
                return
            self._last_state = state
        self._publish(STATE_EVENT, state)

    # --- Вид ----------------------------------------------------------------------------
    def state(self) -> dict[str, Any]:
        with self._lock:
            now = time.time()
            records = []
            for iid, record in self.records.items():
                camera = record.camera
                records.append({
                    "iid": iid,
                    "address": camera.address,
                    "cabinet": camera.cabinet,
                    "camera": camera.camera_name,
                    "caption": camera.caption,
                    "ip_address": camera.ip_address,
                    "credential_error": camera.credential_error,
                    "status": record.status,
                    "online": record.online,
                    "active": record.worker is not None or record.intent,
                    "recording": record.worker is not None,
                    "removed": record.removed,
                    "path": record.path,
                    "size": record.size,
                    "error": record.error,
                    # Длительность: идущая запись - от начала, завершённая - итог.
                    "elapsed": (max(0, now - record.started) if record.worker else record.elapsed)
                    if record.started else -1,
                })
            return {"records": records, "notice": self._store.credentials_notice() if records else ""}

    def camera(self, iid: str) -> CameraModel:
        with self._lock:
            record = self.records.get(iid)
            if record is None or record.removed:
                raise NotFound("Камера не найдена")
            return record.camera

    def record_dir(self, iid: str) -> str:
        """Каталог для «Открыть папку»: каталог текущего файла или куда запись пойдёт сейчас."""
        with self._lock:
            record = self.records.get(iid)
            if record is None:
                raise NotFound("Камера не найдена")
            try:
                home = home_of(record.owner) if record.owner else None
                return str(Path(record.path).parent if record.path else record.camera.record_dir(home=home))
            except (OSError, ValueError):
                raise Invalid("Некорректный каталог записи") from None

    def completed_recordings(self, camera_iids: list[str]) -> list[dict]:
        """Только завершённые файлы; активный путь не выдаётся."""
        with self._lock:
            selected = set(camera_iids)
            active = {record.path for record in self.records.values() if record.worker is not None}
            items = [dict(item) for item in self._history
                     if item.get("camera_iid") in selected and item.get("file") not in active]
            known = {item["file"] for item in items}
            for iid in camera_iids:
                record = self.records.get(iid)
                if record and record.path and record.worker is None and record.path not in active \
                        and record.path not in known:
                    items.append({"file": record.path, "caption": record.camera.caption, "started": record.started})
        available = []
        for item in items:
            try:
                if not Path(item["file"]).is_file() or Path(item["file"]).stat().st_size <= 0:
                    continue
            except OSError:
                continue
            started = item.get("started", 0)
            item["started"] = started if type(started) in (int, float) and math.isfinite(started) and started > 0 else 0
            item["caption"] = item.get("caption") if isinstance(item.get("caption"), str) else ""
            available.append(item)
        return sorted(available, key=lambda item: (item["started"], item["file"]))

    # --- Проверка камеры (первый кадр) ---------------------------------------------------
    def probe(self, client_id: str, camera: CameraModel, timeout: int) -> str:
        """Проверка авторизации и первого кадра в фоне; итог - событие `cameras.probe`."""
        probe_id = uuid4().hex
        cancel = threading.Event()
        with self._lock:
            self._probes[probe_id] = cancel

        def run() -> None:
            from core.media.service import get_media_service
            from core.media.types import OperationContext

            ok, message = False, "Проверка отменена"
            frames = None
            service = get_media_service()
            try:
                context = OperationContext.with_timeout(max(15, timeout * 2), cancel)
                context.check()
                frames = service.camera_frames(camera.rtsp_url, None, context, timeout)
                frame = next(frames, None)
                context.check()
                if frame is None:
                    raise ValueError("RTSP-поток не содержит видеокадра.")
                ok, message = True, "Кадр получен"
            except InterruptedError:
                pass
            except Exception as error:  # noqa: BLE001 - причина показывается окну
                message = service.error(error, "camera").message
            finally:
                if frames is not None:
                    frames.close()
                with self._lock:
                    self._probes.pop(probe_id, None)
                self._publish(PROBE_EVENT, {"client_id": client_id, "probe_id": probe_id, "iid": camera.identifier,
                                            "ok": ok, "message": message})

        CtxThread(target=run, name="camera-probe", daemon=True).start()
        return probe_id

    # --- Поиск путей RTSP по известным камерам -------------------------------------------
    def discover(self, client_id: str, discover_id: str, cameras: list[dict], timeout: int) -> str:
        """Подбор пути потока в фоне: событие `cameras.discover` на камеру, `cameras.discover_done` в конце.

        cameras - [{iid, address, login, password, credential_error}]; iid - ключ строки окна.
        Отмена - `cancel_probe(discover_id)`.
        """
        from core.cameras import discovery
        from core.services.pools import TrackedThreadPoolExecutor

        cancel = threading.Event()
        with self._lock:
            if self._shutdown:
                raise Invalid("Ядро завершает работу")
            if discover_id in self._probes:
                raise Invalid("Поиск с таким номером уже идёт")
            self._probes[discover_id] = cancel

        def one(camera: dict) -> None:
            if cancel.is_set():
                return
            if camera["credential_error"]:
                result = discovery.DiscoveryResult(discovery.CREDENTIALS, message=camera["credential_error"])
            else:
                try:
                    result = discovery.discover_stream(camera["address"], camera["login"], camera["password"],
                                                       timeout, cancel.is_set)
                except Exception as error:  # noqa: BLE001 - причина показывается окну
                    log.warning("Поиск потока камеры %s не удался", camera["address"], exc_info=True)
                    result = discovery.DiscoveryResult(
                        discovery.ERROR, message=redact_camera_text(str(error), (camera["password"],)))
            if result.status == discovery.CANCELLED:
                return
            log.info("Поиск потока камеры %s: %s (путей: %s)", camera["address"], result.status, result.tried)
            self._publish(DISCOVER_EVENT, {"client_id": client_id, "discover_id": discover_id, "iid": camera["iid"],
                                           "status": result.status, "address": result.address,
                                           "vendor": result.vendor, "message": result.message})

        def run() -> None:
            try:
                with TrackedThreadPoolExecutor(max_workers=min(DISCOVER_PARALLEL, max(1, len(cameras))),
                                               thread_name_prefix="camera-discover", label="Поиск потоков камер",
                                               ephemeral=True) as pool:
                    for camera in cameras:
                        pool.submit(one, camera, metadata={"type": "camera-discover", "host": camera["address"]})
            finally:
                with self._lock:
                    self._probes.pop(discover_id, None)
                self._publish(DISCOVER_DONE_EVENT, {"client_id": client_id, "discover_id": discover_id,
                                                    "cancelled": cancel.is_set()})

        CtxThread(target=run, name="camera-discover", daemon=True).start()
        return discover_id

    def cancel_probe(self, probe_id: str) -> bool:
        with self._lock:
            cancel = self._probes.get(probe_id)
        if cancel is None:
            return False
        cancel.set()
        return True

    # --- Завершение ---------------------------------------------------------------------
    def shutdown(self, timeout: float = 20.0) -> None:
        """Остановить записи и дождаться закрытия файлов (до timeout секунд)."""
        with self._lock:
            self._shutdown = True
            for cancel in self._probes.values():
                cancel.set()
            workers = [r.worker for r in self.records.values() if r.worker]
            for record in self.records.values():
                record.intent = False
                if record.worker:
                    record.worker.stop()
        deadline = time.monotonic() + timeout
        for worker in workers:
            worker.thread.join(max(0.0, deadline - time.monotonic()))
        self._stop_event.set()

    def has_active(self) -> bool:
        with self._lock:
            return any(r.worker or r.intent for r in self.records.values())
