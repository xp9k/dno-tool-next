"""Сеансы окон «Удалённая запись»: координатор на окно, действия запросами, итоги событиями.

События (у всех `client_id` и `session_id`):
- `recording.state` {state} - полный вид после каждой смены;
- `recording.log` {line, mode} - строка журнала (mode сеанса: stream или record);
- `recording.snapshot` {size} - ответ супервизора хоста;
- `recording.ssh_checked` {ok, message}, `recording.scanned` {video, audio, monitors, error}
  (кэш сканирования на 5 минут держит клиент: он нужен окну при восстановлении вида),
  `recording.gst_installed` {ok, message};
- `recording.download` {percent}, `recording.downloaded` {output, error};
- `recording.attached` {mode, output, created, remote_state} - окно подключилось к сессии,
  найденной на хосте (`discover`);
- `recording.drained` - закрытие окна завершено (процесс на хосте остановлен или оставлен).

Процесс на хосте живёт без окна и без ядра: закрытие сеанса (`DELETE`), уход клиента
и завершение ядра его не останавливают. Остановка - только действиями `stop` и `shutdown`.
"""

from __future__ import annotations

import threading
import time
import uuid
from typing import Any, Callable

from core.commands.device import Device
from core.errors import Busy, Invalid, NotFound
from core.hosts.recording.coordinator import RecordingCoordinator, RecordingState
from core.hosts.recording.download import RecordingDownload
from core.hosts.recording.local import LocalStreamRecorder
from core.hosts.recording.session import (InstallGStreamer, ListSessions, RecordingSession, Scan, SSHCheck,
                                          prepare_settings)

class _Window:
    def __init__(self, session_id: str, client_id: str, device: Device, owner: Any = None) -> None:
        self.session_id = session_id
        self.client_id = client_id
        # Пользователь клиента: загруженная запись создаётся от его имени.
        self.owner = owner
        self.device = device
        self.coordinator: RecordingCoordinator | None = None
        self.revision = 0
        self.checking = False
        self.scanning = False
        self.installing = False
        self.discovering = False
        self.download: RecordingDownload | None = None
        # Окно закрыто: сеанс забывается после завершения.
        self.forget = False
        self.event: Callable[..., None] = lambda kind, data=None: None


class RecordingService:
    def __init__(self, publish: Callable[[str, dict], Any], hosts: Callable[[str], dict],
                 local: LocalStreamRecorder | None = None) -> None:
        self._publish = publish
        self._hosts = hosts
        # Запись трансляции на этот компьютер: живёт в ядре дольше окна.
        self.local = local or LocalStreamRecorder(publish)
        self._lock = threading.Lock()
        self._windows: dict[str, _Window] = {}

    # --- Сеансы окон --------------------------------------------------------------
    def open(self, client_id: str, iid: str, owner: Any = None) -> dict[str, Any]:
        try:
            host = self._hosts(iid)
        except Exception:  # noqa: BLE001 - хоста нет в списке
            raise NotFound("Хост не найден") from None
        session_id = uuid.uuid4().hex
        window = _Window(session_id, client_id, Device.from_host(host), owner)

        def event(kind: str, data: dict[str, Any] | None = None) -> None:
            self._publish(kind, {"client_id": client_id, "session_id": session_id, **(data or {})})

        def changed() -> None:
            event("recording.state", {"state": self._state(window)})

        def snapshot(result: dict) -> None:
            viewers = result.get("viewers")
            event("recording.snapshot", {"size": int(result.get("size") or 0),
                                         "viewers": viewers if isinstance(viewers, int) else None,
                                         "restarts": int(result.get("restarts") or 0)})

        def log(line: str) -> None:
            session = window.coordinator.session
            event("recording.log", {"line": line, "mode": session.mode if session else ""})

        def drained() -> None:
            event("recording.drained")
            with self._lock:
                # Окно закрыто клиентом или клиент ушёл: сеанс больше не нужен.
                if self._windows.get(session_id) is window and window.forget:
                    self._windows.pop(session_id, None)

        window.event = event
        window.coordinator = RecordingCoordinator(changed, snapshot, log, drained)
        with self._lock:
            self._windows[session_id] = window
        return {"session_id": session_id, "state": self._state(window)}

    def _window(self, session_id: str, client_id: str | None) -> _Window:
        with self._lock:
            window = self._windows.get(session_id)
        if window is None or (client_id and window.client_id != client_id):
            raise NotFound("Сеанс удалённой записи не найден")
        return window

    def state(self, session_id: str, client_id: str | None = None) -> dict[str, Any]:
        window = self._window(session_id, client_id)
        with window.coordinator.lock:
            return self._state(window)

    def _state(self, window: _Window) -> dict[str, Any]:
        coordinator = window.coordinator
        window.revision += 1
        session = coordinator.session
        return {
            "revision": window.revision,
            "state": coordinator.state.value,
            "code": coordinator.state.name.lower(),
            "active": coordinator.active,
            "mode": session.mode if session else "",
            # С логином и паролем, если поток защищён: URL для плеера и копирования.
            "url": session.player_url if session else "",
            "protected": bool(session and session.password),
            "created": session.created if session else 0.0,
            "viewers": coordinator.viewers,
            "restarts": coordinator.restarts,
            "output": session.output if session else "",
            "operation": coordinator.operation is not None,
            "stopping": coordinator.state == RecordingState.STOPPING,
            "stop_unconfirmed": coordinator.stop_unconfirmed,
            "closing": coordinator.closing,
            "drained": coordinator.drained,
            "downloadable": coordinator.downloadable,
            "workers": len(coordinator.workers),
            "checking": window.checking,
            "scanning": window.scanning,
            "installing": window.installing,
            "discovering": window.discovering,
            "downloading": window.download is not None,
        }

    def close(self, session_id: str, client_id: str | None = None) -> bool:
        """Окно ушло: сеанс отсоединяется (процесс на хосте работает) и забывается."""
        with self._lock:
            window = self._windows.get(session_id)
            if window is None or (client_id and window.client_id != client_id):
                return False
            window.forget = True
        coordinator = window.coordinator
        with coordinator.lock:
            if coordinator.drained:
                with self._lock:
                    self._windows.pop(session_id, None)
                return True
            if coordinator.closing:
                # Остановка по закрытию окна уже идёт: сеанс забудется после неё.
                return True
            coordinator.detach()
        return True

    def close_client(self, client_id: str) -> None:
        with self._lock:
            windows = [w for w in self._windows.values() if w.client_id == client_id]
        for window in windows:
            self.close(window.session_id)

    def stop(self, timeout: float = 5.0) -> None:
        """Завершение ядра: сеансы отсоединяются, процессы на хостах продолжают работу."""
        with self._lock:
            windows = list(self._windows.values())
        for window in windows:
            self.close(window.session_id)
        deadline = time.monotonic() + timeout
        for window in windows:
            window.coordinator.join(max(0.0, deadline - time.monotonic()))
        with self._lock:
            self._windows.clear()

    # --- Действия -----------------------------------------------------------------
    def action(self, session_id: str, client_id: str | None, action: str, body: dict[str, Any]) -> dict[str, Any]:
        window = self._window(session_id, client_id)
        coordinator = window.coordinator
        handlers = {
            "check_ssh": self._check_ssh,
            "scan": self._scan,
            "install_gstreamer": self._install,
            "start": self._start,
            "stop": lambda w, b: self._stop(w, w.coordinator.stop),
            "poll": lambda w, b: w.coordinator.poll(),
            "shutdown": lambda w, b: self._stop(w, w.coordinator.shutdown),
            "detach": lambda w, b: w.coordinator.detach(),
            "discover": self._discover,
            "abandon": lambda w, b: w.coordinator.abandon(),
            "download": self._download,
            "cancel_download": self._cancel_download,
            "local_start": self._local_start,
            "local_stop": lambda w, b: {"stopped": self.local.stop(w.device.iid)},
        }
        handler = handlers.get(action)
        if handler is None:
            raise Invalid("Неизвестное действие")
        with coordinator.lock:
            reply = handler(window, body) or {}
            reply["state"] = self._state(window)
        return reply

    @staticmethod
    def _busy(window: _Window) -> bool:
        coordinator = window.coordinator
        return (coordinator.active or window.download is not None or coordinator.closing
                or window.scanning or window.installing or window.discovering)

    def _check_ssh(self, window: _Window, body: dict) -> dict:
        coordinator = window.coordinator
        if window.checking or coordinator.closing:
            raise Busy("Проверка уже выполняется")
        window.checking = True
        worker = SSHCheck(window.device)

        def apply() -> None:
            window.checking = False
            if not coordinator.closing:
                ok, message = worker.result or (False, worker.error)
                window.event("recording.ssh_checked", {"ok": bool(ok), "message": message})

        coordinator.own(worker, apply, "recording-check")
        return {"started": True}

    def _scan(self, window: _Window, body: dict) -> dict:
        coordinator = window.coordinator
        if window.scanning or coordinator.closing:
            raise Busy("Сканирование уже выполняется")
        window.scanning = True
        worker = Scan(window.device, bool(body.get("monitors")))

        def apply() -> None:
            window.scanning = False
            if coordinator.closing:
                return
            if worker.result is None:
                window.event("recording.scanned", {"video": [], "audio": [], "monitors": [],
                                                   "error": worker.error or "Нет результата"})
                return
            video_found, audio_found, monitors_found = worker.result
            window.event("recording.scanned", {"video": video_found, "audio": audio_found,
                                               "monitors": monitors_found, "error": ""})

        coordinator.own(worker, apply, "recording-scan")
        return {"started": True}

    def _install(self, window: _Window, body: dict) -> dict:
        coordinator = window.coordinator
        if coordinator.active or coordinator.closing or window.installing:
            raise Busy("Установка недоступна")
        window.installing = True
        worker = InstallGStreamer(window.device)

        def apply() -> None:
            window.installing = False
            window.event("recording.gst_installed",
                         {"ok": not worker.error, "message": worker.error or worker.result})

        coordinator.own(worker, apply, "recording-install")
        return {"started": True}

    def _start(self, window: _Window, body: dict) -> dict:
        if self._busy(window):
            raise Busy("Сеанс уже выполняется")
        mode = str(body.get("mode") or "")
        if mode not in ("stream", "record"):
            raise Invalid("Неизвестный режим")
        settings = body.get("settings")
        if not isinstance(settings, dict):
            raise Invalid("Нет параметров захвата")
        try:
            settings = prepare_settings(settings, body.get("device_entry") or None, body.get("monitor") or None)
            if not str(settings.get("capture_input") or ""):
                raise ValueError("Укажите источник захвата")
            output = ""
            if mode == "record":
                name = str(body.get("filename") or "").strip()
                if not name or name in (".", "..") or "/" in name or "\\" in name or "\0" in name:
                    raise ValueError("Укажите имя файла без пути")
                directory = str(body.get("directory") or "").strip()
                if not directory.startswith("/"):
                    raise ValueError("Укажите абсолютный путь на сервере")
                output = f"{directory.rstrip('/') or '/tmp'}/{name}"
            started = window.coordinator.start(window.device, settings, mode, output, bool(body.get("protect")))
        except (ValueError, TypeError, KeyError) as error:
            raise Invalid(str(error)) from None
        if not started:
            raise Busy("Сеанс уже выполняется")
        return {"started": True, "output": output}

    def _discover(self, window: _Window, body: dict) -> dict:
        """Найти на хосте сессию, запущенную раньше, и подключиться к ней."""
        if self._busy(window):
            raise Busy("Сеанс уже выполняется")
        coordinator = window.coordinator
        window.discovering = True
        worker = ListSessions(window.device)

        def apply() -> None:
            window.discovering = False
            if coordinator.closing or coordinator.active:
                return
            if worker.error:
                window.event("recording.log", {"line": "[WARN] Сессии на хосте не проверены: " + worker.error,
                                               "mode": ""})
                return
            entry = pick_remote_session(worker.result)
            if entry is None:
                return
            try:
                session = RecordingSession.from_remote(window.device, entry)
            except (TypeError, ValueError) as error:
                window.event("recording.log", {"line": "[WARN] Сессия на хосте не прочитана: " + str(error),
                                               "mode": ""})
                return
            window.event("recording.attached", {"mode": session.mode, "output": session.output,
                                                "created": session.created,
                                                "remote_state": str(entry.get("state") or "")})
            coordinator.attach(session)

        coordinator.own(worker, apply, "recording-discover")
        return {"started": True}

    def _download(self, window: _Window, body: dict) -> dict:
        coordinator = window.coordinator
        if not coordinator.downloadable or window.download is not None or coordinator.closing:
            raise Busy("Загрузка недоступна")
        target = str(body.get("target") or "")
        if not target:
            raise Invalid("Не указан файл")
        last = {"percent": -1}

        def progress(percent: int) -> None:
            if percent != last["percent"]:
                last["percent"] = percent
                window.event("recording.download", {"percent": percent})

        worker = RecordingDownload(coordinator.session.device, coordinator.session.output, target, progress,
                                   window.owner)
        window.download = worker

        def apply() -> None:
            window.download = None
            window.event("recording.downloaded", {"output": worker.output, "error": worker.error})

        coordinator.own(worker, apply, "recording-download")
        return {"started": True}

    def _stop(self, window: _Window, stop: Callable[[], None]) -> None:
        """Остановка трансляции окном останавливает и её запись на этом компьютере."""
        session = window.coordinator.session
        if session is not None and session.mode == "stream":
            self.local.stop(window.device.iid)
        stop()

    def _local_start(self, window: _Window, body: dict) -> dict:
        coordinator = window.coordinator
        session = coordinator.session
        if (session is None or session.mode != "stream" or coordinator.closing
                or coordinator.state not in (RecordingState.RUNNING, RecordingState.RESTARTING)):
            raise Busy("Трансляция не запущена")
        return {"local": self.local.start(window.device.iid, window.device.name or window.device.host,
                                          session.player_url, str(body.get("directory") or ""), window.owner)}

    def _cancel_download(self, window: _Window, body: dict) -> dict:
        if window.download is not None:
            window.download.cancel()
        return {}


def pick_remote_session(sessions: list[dict]) -> dict | None:
    """Сначала самая новая работающая сессия, иначе итог, который оператор не видел."""

    def created(entry: dict) -> float:
        try:
            return float((entry.get("meta") or {}).get("created") or 0)
        except (TypeError, ValueError):
            return 0.0

    ordered = sorted(sessions, key=created, reverse=True)
    for entry in ordered:
        if entry.get("state") in ("running", "starting", "restarting"):
            return entry
    for entry in ordered:
        if entry.get("state") in ("completed", "error") and not entry.get("acknowledged"):
            return entry
    return None
