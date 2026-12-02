"""Проверка и загрузка обновлений программы (GitHub Releases).

Источник - релизы репозитория `REPO` с тегами версий (`vX.Y.Z`). Скачивается сборка для
этой системы: `dno-tool-<версия>-windows.zip` в Windows (переносная сборка - `-windows-portable.zip`); на Linux (МОС) пакет
`dno-tool-<версия>-1.mos12|mos13.x86_64.rpm` выпуска, который стоит на машине (`/etc/os-release`:
пакет собран под Qt системы, чужой выпуск не поставится или упадёт). Нет пакета этого выпуска -
ближайший более старый, затем более новый. Копия не из пакета предпочитает архив
`dno-tool-<версия>-mos.zip`, если он есть в релизе.
GitHub недоступен - проверяется резервная страница загрузки (`fallback_url` для ручной
загрузки); недоступна и она - проверка молчит.

Загрузка идёт в каталог «Загрузки» пользователя, по одной на клиента. Ход - событие
`updates.progress` {client_id, text}, итог - `updates.finished` {client_id, success, message,
path, download_dir, new_version, kind}. Отмена (закрытие окна или потока событий клиента)
удаляет неполный файл.
"""

from __future__ import annotations

import json
import logging
import os
import platform
import re
import subprocess
import sys
import threading
from core.context import CtxThread
import time
import urllib.error
import urllib.request
from pathlib import Path
from typing import Any, Callable

from core.commands.library import create_https_context
from core.errors import Conflict
from core.session_user import SessionUser, as_user, home_of

log = logging.getLogger(__name__)

REPO = "xp9k/dno-tool-next"
GITHUB_API = "https://api.github.com"
FALLBACK_UPDATE_URL = (
    "https://syno.xp9k.ru/d/s/17AbafYwPMRUXfKJca9f6VZDYdH7Nygg/P4VP6sAtFMohJRFQ-_1ZjLgQL_qCLa6E-obXgVQySHg0"
)
PRODUCT = "dno-tool"
PROGRESS_EVENT = "updates.progress"
FINISHED_EVENT = "updates.finished"
CHUNK = 64 * 1024
PROGRESS_INTERVAL_SEC = 0.25


def current_version() -> str:
    from protocol import __version__

    return __version__


def is_version_tag(tag: str) -> bool:
    """Тег - версия: `vX.Y.Z` или `X.Y.Z`."""
    parts = tag.lstrip("v").split(".")
    return len(parts) >= 2 and all(part.isdigit() for part in parts)


def version_key(version: str) -> list[int]:
    return [int(part) for part in version.lstrip("v").split(".") if part.isdigit()]


def is_installed_as_package() -> bool:
    """Копия установлена системным пакетом (RPM): только Linux, проверка `rpm -qf`."""
    if platform.system() != "Linux":
        return False
    executable = sys.executable if getattr(sys, "frozen", False) else os.path.abspath(sys.argv[0])
    try:
        result = subprocess.run(["rpm", "-qf", executable], stdout=subprocess.DEVNULL,
                                stderr=subprocess.DEVNULL, timeout=5)
    except (FileNotFoundError, subprocess.TimeoutExpired, OSError):
        return False
    return result.returncode == 0


def _headers(accept: str = "application/vnd.github.v3+json") -> dict[str, str]:
    headers = {"User-Agent": "dno-tool-updater", "Accept": accept}
    token = os.environ.get("GITHUB_TOKEN_READ", "")
    if token:
        headers["Authorization"] = f"token {token}"
    return headers


def _fetch_json(url: str) -> Any:
    request = urllib.request.Request(url, headers=_headers())
    try:
        with urllib.request.urlopen(request, timeout=15, context=create_https_context()) as response:
            return json.loads(response.read().decode("utf-8"))
    except urllib.error.HTTPError as error:
        if error.code == 401:
            raise PermissionError("Invalid GitHub token.") from None
        if error.code == 404:
            raise FileNotFoundError("Release not found.") from None
        raise
    except urllib.error.URLError as error:
        raise ConnectionError(f"Network error: {error.reason}") from None


def _api() -> str:
    """Адрес API релизов; `DNO_UPDATE_API` подменяет его (тесты: локальный сервер или закрытый порт)."""
    return os.environ.get("DNO_UPDATE_API") or GITHUB_API


def _fallback_url() -> str:
    return os.environ.get("DNO_UPDATE_FALLBACK") or FALLBACK_UPDATE_URL


def latest_release() -> dict[str, Any]:
    """Последний релиз с тегом версии (у `latest` тег может быть не версией)."""
    release = _fetch_json(f"{_api()}/repos/{REPO}/releases/latest")
    if is_version_tag(release.get("tag_name", "")):
        return release
    releases = [item for item in _fetch_json(f"{_api()}/repos/{REPO}/releases?per_page=100")
                if is_version_tag(item.get("tag_name", ""))]
    if not releases:
        raise FileNotFoundError("No versioned releases found.")
    return max(releases, key=lambda item: version_key(item["tag_name"]))


def fallback_available(url: str = "", timeout: int = 10) -> bool:
    """Резервная страница загрузки отвечает (HEAD, HTTP 200)."""
    url = url or _fallback_url()
    request = urllib.request.Request(url, method="HEAD", headers={"User-Agent": "dno-tool-updater"})
    try:
        with urllib.request.urlopen(request, timeout=timeout, context=create_https_context()) as response:
            return getattr(response, "status", response.getcode()) == 200
    except (urllib.error.URLError, ConnectionError, OSError, ValueError):
        return False


def system_target() -> str:
    system = platform.system()
    if system == "Windows":
        # Переносная сборка обновляется своим архивом: в обычном системные данные в ProgramData.
        from protocol.paths import portable_build

        return "windows-portable" if portable_build() else "windows"
    if system == "Linux":
        return "mos"
    return ""


def mos_release(path: str = "") -> int | None:
    """Выпуск МОС этой машины (12, 13) по `/etc/os-release`; `None` - не МОС или не определён.

    `DNO_OS_RELEASE` подменяет файл (тесты)."""
    path = path or os.environ.get("DNO_OS_RELEASE") or "/etc/os-release"
    values: dict[str, str] = {}
    try:
        for line in Path(path).read_text(encoding="utf-8", errors="replace").splitlines():
            key, separator, value = line.partition("=")
            if separator and not key.startswith("#"):
                values[key.strip()] = value.strip().strip("\"'")
    except OSError:
        return None
    family = f"{values.get('ID', '')} {values.get('ID_LIKE', '')}".lower()
    if "mos" not in family and "rosa" not in family:
        return None
    # В МОС 12 VERSION_ID - 2021.1 (платформа ROSA), номер выпуска - ROSA_OS_VERSION и VERSION.
    for key in ("ROSA_OS_VERSION", "VERSION", "VERSION_CODENAME"):
        match = re.fullmatch(r"\d{1,2}", values.get(key, ""))
        if match:
            return int(match.group())
    return None


def _rpm_release(name: str) -> int | None:
    """Выпуск МОС, под который собран пакет: `dno-tool-0.20.0-1.mos13.x86_64.rpm` -> 13."""
    match = re.search(r"\.mos(\d+)\.", name)
    return int(match.group(1)) if match else None


def choose_rpm(rpms: list[dict[str, Any]], machine: str, release: int | None) -> dict[str, Any] | None:
    """Пакет под выпуск `release`: точный, иначе ближайший старее, иначе ближайший новее.

    Выпуск не определён - самый новый. Пакет без метки выпуска (прежнее имя) берётся в последнюю очередь."""
    def rank(item: dict[str, Any]) -> tuple:
        name = item["name"]
        built = _rpm_release(name)
        if built is None:
            order = (3, 0)
        elif release is None:
            order = (0, -built)
        elif built == release:
            order = (0, 0)
        elif built < release:
            order = (1, release - built)
        else:
            order = (2, built - release)
        return (machine not in name.lower(), order, name)

    return min(rpms, key=rank) if rpms else None


def choose_asset(release: dict[str, Any], version: str, target: str, package: bool,
                 os_release: int | None = None) -> dict[str, Any] | None:
    """Файл релиза для этой системы: zip сборки или, для копии из пакета на Linux, пакет RPM.

    `os_release` - выпуск МОС машины (`mos_release()`), нужен для выбора между пакетами МОС 12 и 13."""
    assets = [item for item in release.get("assets", []) if isinstance(item, dict) and item.get("name")]
    archive = next((item for item in assets if item["name"] == f"{PRODUCT}-{version}-{target}.zip"), None)
    if target != "mos":
        return archive
    machine = (platform.machine() or "x86_64").lower()
    rpm = choose_rpm([item for item in assets
                      if item["name"].startswith(f"{PRODUCT}-{version}-") and item["name"].endswith(".rpm")],
                     machine, os_release)
    if package:
        return rpm or archive
    return archive or rpm


def check_for_update() -> dict[str, Any]:
    """Версии и доступность обновления; GitHub недоступен - `fallback_url` или молчание."""
    current = current_version()
    result: dict[str, Any] = {"update_available": False, "current_version": current, "latest_version": current,
                              "latest_tag": "", "release_notes": "", "fallback_url": None, "error": None,
                              "package": is_installed_as_package(), "asset": ""}
    try:
        release = latest_release()
        tag = release.get("tag_name", "")
        latest = tag.lstrip("v")
        result.update(latest_tag=tag, latest_version=latest, release_notes=release.get("body", "") or "")
        if version_key(latest) > version_key(current):
            result["update_available"] = True
            asset = choose_asset(release, latest, system_target(), result["package"], mos_release())
            result["asset"] = asset["name"] if asset else ""
    except Exception as error:  # noqa: BLE001 - GitHub недоступен: резервная страница или молчание
        log.debug("Обновления: GitHub недоступен: %s", error)
        if fallback_available():
            result["fallback_url"] = _fallback_url()
    return result


def downloads_dir(owner: SessionUser | None = None) -> Path:
    """Каталог «Загрузки» пользователя (создаётся при отсутствии).

    owner - пользователь сеанса, когда ядро работает от root: каталог создаётся от его имени.
    """
    if platform.system() == "Windows":
        folder = Path(os.environ.get("USERPROFILE", "")) / "Downloads"
    elif owner is not None:
        folder = home_of(owner) / "Downloads"
    else:
        xdg = os.environ.get("XDG_DOWNLOAD_DIR", "")
        folder = Path(xdg) if xdg and Path(xdg).is_dir() else Path.home() / "Downloads"
    if not folder.is_dir():
        with as_user(owner):
            folder.mkdir(parents=True, exist_ok=True)
    return folder


class _Download:
    def __init__(self, client_id: str, owner: SessionUser | None = None) -> None:
        self.client_id = client_id
        self.owner = owner
        self.cancel = threading.Event()
        self.thread: threading.Thread | None = None


class UpdateService:
    """Загрузки обновления по клиентам ядра; проверка - `check_for_update` без состояния."""

    def __init__(self, publish: Callable[[str, dict], Any]) -> None:
        self._publish = publish
        self._lock = threading.Lock()
        self._downloads: dict[str, _Download] = {}

    def check(self) -> dict[str, Any]:
        return check_for_update()

    def start(self, client_id: str, owner: SessionUser | None = None) -> dict[str, Any]:
        with self._lock:
            if client_id in self._downloads:
                raise Conflict("Загрузка обновления уже идёт")
            job = _Download(client_id, owner)
            self._downloads[client_id] = job
        job.thread = CtxThread(target=self._run, args=(job,), daemon=True, name="update-download")
        job.thread.start()
        return {"started": True}

    def cancel_client(self, client_id: str) -> bool:
        with self._lock:
            job = self._downloads.get(client_id)
        if job is None:
            return False
        job.cancel.set()
        return True

    def stop(self) -> None:
        with self._lock:
            jobs = list(self._downloads.values())
        for job in jobs:
            job.cancel.set()

    def _progress(self, job: _Download, text: str) -> None:
        self._publish(PROGRESS_EVENT, {"client_id": job.client_id, "text": text})

    def _finish(self, job: _Download, **result: Any) -> None:
        with self._lock:
            self._downloads.pop(job.client_id, None)
        if result.pop("cancelled", False):
            return
        self._publish(FINISHED_EVENT, {"client_id": job.client_id, "path": "", "download_dir": "", "kind": "",
                                       "new_version": current_version(), **result})

    def _run(self, job: _Download) -> None:
        # Файл загрузки создаётся от имени пользователя клиента (ядро может работать от root).
        with as_user(job.owner):
            self._download(job)

    def _download(self, job: _Download) -> None:
        target = system_target()
        if not target:
            self._finish(job, success=False, message=f"Unsupported OS: {platform.system()}")
            return
        destination: Path | None = None
        try:
            self._progress(job, "Получение информации о релизе...")
            release = latest_release()
            version = release.get("tag_name", "").lstrip("v")
            asset = choose_asset(release, version, target, is_installed_as_package(), mos_release())
            if asset is None:
                self._finish(job, success=False, new_version=version,
                             message=f"Archive {PRODUCT}-{version}-{target}.zip not found.")
                return
            name = asset["name"]
            url = asset.get("url") or asset.get("browser_download_url")
            folder = downloads_dir(job.owner)
            destination = folder / name
            request = urllib.request.Request(url, headers=_headers("application/octet-stream"))
            self._progress(job, f"Загрузка {name}...")
            with urllib.request.urlopen(request, timeout=120, context=create_https_context()) as response:
                total = int(response.headers.get("Content-Length") or 0)
                done = 0
                shown = 0.0
                with open(destination, "wb") as stream:
                    while True:
                        if job.cancel.is_set():
                            break
                        chunk = response.read(CHUNK)
                        if not chunk:
                            break
                        stream.write(chunk)
                        done += len(chunk)
                        now = time.monotonic()
                        if now - shown >= PROGRESS_INTERVAL_SEC:
                            shown = now
                            mb_done = done / (1024 * 1024)
                            self._progress(job, f"Загрузка: {mb_done:.1f} / {total / (1024 * 1024):.1f} МБ"
                                           if total > 0 else f"Загрузка: {mb_done:.1f} МБ")
            if job.cancel.is_set():
                # Окно закрыто: неполный файл не должен выглядеть загруженным.
                destination.unlink(missing_ok=True)
                self._finish(job, cancelled=True)
                return
            kind = "rpm" if name.endswith(".rpm") else "zip"
            self._finish(job, success=True, message=f"Архив сохранён: {destination}", path=str(destination),
                         download_dir=str(folder), new_version=version, kind=kind)
        except PermissionError as error:
            self._fail(job, destination, f"Ошибка авторизации: {error}")
        except ConnectionError as error:
            self._fail(job, destination, f"Сетевая ошибка: {error}")
        except Exception as error:  # noqa: BLE001 - итог с текстом ошибки
            self._fail(job, destination, f"Ошибка: {error}")

    def _fail(self, job: _Download, destination: Path | None, message: str) -> None:
        if destination is not None:
            try:
                destination.unlink(missing_ok=True)
            except OSError:
                pass
        self._finish(job, success=False, message=message)
