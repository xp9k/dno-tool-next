"""Профиль на ESP, вид загрузки (оператор, задание, вручную) и файлы Recovery на ESP."""

from __future__ import annotations

import json
import os
import re
import threading
import time
from pathlib import Path
from typing import Any, Callable

import remote_clone as host

import journal
from journal import record

# Окно загрузки по запросу оператора и задания (с): запрос старше - обычное меню.
OPERATOR_WINDOW = 600
JOB_WINDOW = 1800
ESP_MOUNT = Path("/run/esp")
# Журналы сеансов на ESP: EFI/DNO/logs/<дата>-<вид загрузки>.log, хранятся последние LOG_KEEP.
LOG_FOLDER = "logs"
LOG_KEEP = 10
LOG_PERIOD = 30
LOG_READ_MAX = 2 * 1024 * 1024
# Имя файла журнала сеанса на эту загрузку (tmpfs): консоль, перезапущенная после сбоя, дописывает тот же файл.
SESSION_NAME = Path("/run/dno-session-log")
esp_lock = threading.Lock()


def load_profile(path: Path, installed: bool) -> dict[str, Any]:
    """Однократно потребляем разрешение BootNext. Сеть и сертификат остаются на ESP.

    boot: operator - вход оператора по BootNext, job - задание (job.json переименован в job.running.json:
    задание выполняется не больше одного раза), manual - меню UEFI, USB или устаревший запрос."""
    cfg = host.read_recovery_conf(path)
    expires = cfg.pop("expires")
    stamp = cfg.pop("rtc", 0)
    mode = cfg.pop("mode", "")
    job_id = cfg.pop("job", "")
    if installed and expires:
        host.write_recovery_conf(path, cfg)
    cfg["boot"] = "manual"
    if installed and expires:
        fresh = operator_boot(expires, stamp, JOB_WINDOW if mode == "job" else OPERATOR_WINDOW)
        cfg["automatic"] = bool(cfg["peer"] and fresh)
        if mode == "job" and job_id:
            job = take_job(path.parent, job_id, fresh)
            if job:
                cfg["job"] = job
                cfg["boot"] = "job"
                # Ошибка задания оставляет Recovery ждать оператора: правило простоя (30 минут) - как у входа оператора.
                cfg["automatic"] = True
        elif cfg["automatic"]:
            cfg["boot"] = "operator"
    if installed:
        cfg["interrupted"] = interrupted_job(path.parent, cfg.get("job", {}).get("id", ""))
    return cfg


def operator_boot(expires: int, stamp: int, window: int = OPERATOR_WINDOW) -> bool:
    """Загрузка по запросу оператора: с записи запроса прошло не больше window секунд.

    Время считается по аппаратным часам (stamp - их показание при запросе): время системы
    после перезагрузки расходится с ним на часовой пояс, если система держит часы в местном времени.
    Без показания (запрос старой версии или часов нет) - по времени системы, как раньше.
    """
    now = host.rtc_seconds()
    elapsed = now - stamp if stamp and now else time.time() - (expires - window)
    if -60 <= elapsed < window:
        return True
    record(f"Запрос оператора устарел ({int(elapsed)} с): открыто обычное меню")
    return False


def _read_json(path: Path) -> Any:
    try:
        return json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return None


def take_job(folder: Path, job_id: str, fresh: bool) -> dict[str, Any]:
    """Задание из job.json: свежее - переименовывается в job.running.json (до начала работы: после сбоя
    повторно оно не выполнится), устаревшее - в job.expired.json (ядро увидит, что задание не выполнялось)."""
    source = folder / "job.json"
    job = _read_json(source)
    if not isinstance(job, dict) or job.get("id") != job_id:
        record(f"Задание {job_id} не найдено на разделе EFI: открыто обычное меню")
        return {}
    target = folder / ("job.running.json" if fresh else "job.expired.json")
    try:
        os.replace(source, target)
        os.sync()
    except OSError as error:
        record(f"Задание {job_id} не принято: {error}")
        return {}
    if not fresh:
        record(f"Задание {job_id} не выполнялось: Recovery загрузился позже срока")
        return {}
    record(f"Задание {job_id}, операций: {len(job.get('texts') or [])}")
    return job


def interrupted_job(folder: Path, current: str) -> dict[str, Any]:
    """Задание прежней загрузки Recovery, начатое, но без итога (сбой питания, перезагрузка во время шага)."""
    job = _read_json(folder / "job.running.json")
    if not isinstance(job, dict) or not job.get("id") or job.get("id") == current:
        return {}
    if (folder / "job.result.json").is_file():
        return {}
    record(f"Задание {job['id']} прошлой загрузки прервано: итога нет. Проверьте разделы")
    return {"id": str(job["id"]), "total": len(job.get("texts") or [])}


def boot_request() -> dict[str, Any]:
    """Только ESP текущей загрузки. У USB прошивка может не указать раздел в BootCurrent."""
    info = host.efi_inspect()
    entry = next((e for e in info["entries"] if e["num"] == info["current"]), None)
    installed = bool(entry and entry["label"] == host.RECOVERY_LABEL
                     and entry["file"].lower() == host.RECOVERY_EFI.lower())
    device = entry["device"] if entry else ""
    if not device:
        var = Path(host.EFIVARS) / "LoaderDevicePartUUID-4a67b082-0a4c-41cf-b6c7-440b29bb8c4f"
        if var.is_file():
            uuid = var.read_bytes()[4:].decode("utf-16-le").rstrip("\0").lower()
            matches = [n["path"] for n in host.lsblk_nodes() if uuid and n["partuuid"] == uuid]
            if len(matches) == 1:
                device = matches[0]
    if not device:
        record("Прошивка не указала раздел, с которого загружен Recovery: ключа ядра нет")
        return {}
    # Установленный Recovery держит профиль в EFI/DNO, и при загрузке из меню прошивки не записью
    # «DNO Recovery» тоже; однократный вход оператора потребляется только у записи «DNO Recovery».
    # EFI/BOOT - профиль загрузочного USB.
    for folder in ("EFI/DNO", "EFI/BOOT"):
        try:
            profile = read_profile(device, installed and folder == "EFI/DNO", folder)
        except Exception as error:
            record(f"{folder}/{host.RECOVERY_CONF} на {device}: {error}")
            continue
        if profile:
            hd = (entry or {}).get("hd") or {}
            partuuid = str(hd.get("signature") or "").lower() if hd.get("table") == "gpt" else ""
            # Файлы Recovery на ESP (задание, журналы) пишет только установленный Recovery.
            profile["esp"] = {"device": device, "folder": folder, "partuuid": partuuid or "",
                              "writable": folder == "EFI/DNO"}
            return profile
    record(f"На {device} нет EFI/DNO/{host.RECOVERY_CONF}: ключа ядра нет")
    return {}


def read_profile(device: str, installed: bool, folder: str) -> dict[str, Any]:
    """Профиль folder/recovery.conf раздела EFI; installed - запись разрешена (однократный вход потребляется)."""
    with esp_lock:
        ESP_MOUNT.mkdir(exist_ok=True)
        flags = "nodev,noexec,nosuid" + ("" if installed else ",ro")
        host.run(["mount", "-t", "vfat", "-o", flags, device, str(ESP_MOUNT)])
        try:
            path = ESP_MOUNT / folder / host.RECOVERY_CONF
            return load_profile(path, installed) if path.is_file() else {}
        finally:
            host.run(["umount", str(ESP_MOUNT)])


def esp_access(cfg: dict[str, Any], action: Callable[[Path], Any], write: bool = True) -> Any:
    """Подключить ESP Recovery на время action(папка Recovery) и отключить. Раздел ищется по PARTUUID:
    номер устройства мог смениться после изменений разметки."""
    esp = cfg.get("esp") or {}
    if not esp.get("device"):
        raise ValueError("Раздел EFI Recovery неизвестен")
    if write and not esp.get("writable"):
        raise ValueError("Recovery загружен не с раздела EFI: файлы Recovery не пишутся")
    device = esp["device"]
    if esp.get("partuuid"):
        device = next((n["path"] for n in host.lsblk_nodes() if n["partuuid"] == esp["partuuid"]), device)
    with esp_lock:
        ESP_MOUNT.mkdir(exist_ok=True)
        flags = "nodev,noexec,nosuid" + ("" if write else ",ro")
        host.run(["mount", "-t", "vfat", "-o", flags, device, str(ESP_MOUNT)])
        try:
            return action(ESP_MOUNT / esp["folder"])
        finally:
            if write:
                os.sync()
            host.run(["umount", str(ESP_MOUNT)], check=False)


def write_file(folder: Path, name: str, text: str) -> None:
    """Файл на ESP целиком через временный (FAT не умеет атомарно, но обрыв не оставит половину старого)."""
    temporary = folder / (name + ".tmp")
    with open(temporary, "w", encoding="utf-8") as handle:
        handle.write(text)
        handle.flush()
        os.fsync(handle.fileno())
    os.replace(temporary, folder / name)


# --- журнал сеанса на ESP ---------------------------------------------------------------------

# written - сквозной номер первой строки journal.history, ещё не записанной в файл (journal.since).
session_log: dict[str, Any] = {"name": "", "written": 0, "failed": False}


def session_log_name(cfg: dict[str, Any]) -> str:
    """Имя файла журнала этой загрузки: прежнее (консоль запущена заново) или новое по времени и виду загрузки."""
    try:
        name = SESSION_NAME.read_text(encoding="utf-8").strip()
    except OSError:
        name = ""
    if re.fullmatch(r"[0-9A-Za-z_.-]{1,80}\.log", name):
        return name
    name = time.strftime("%Y%m%d-%H%M%S-") + str(cfg.get("boot") or "manual") + ".log"
    try:
        SESSION_NAME.write_text(name, encoding="utf-8")
    except OSError:
        pass
    return name


def start_session_log(cfg: dict[str, Any], busy: Callable[[], bool]) -> None:
    """Журнал сеанса раз в LOG_PERIOD секунд дописывается в EFI/DNO/logs (только установленный Recovery);
    пока идёт операция с дисками (busy), ESP не трогается."""
    if not (cfg.get("esp") or {}).get("writable"):
        return
    session_log["name"] = session_log_name(cfg)

    def loop() -> None:
        while True:
            time.sleep(LOG_PERIOD)
            if not busy():
                flush_session_log(cfg)

    threading.Thread(target=loop, name="session-log", daemon=True).start()


def flush_session_log(cfg: dict[str, Any]) -> None:
    """Дописать в файл сеанса строки журнала, которых там ещё нет. Строки, отброшенные журналом до записи
    (больше HISTORY_LIMIT между записями), отмечаются строкой пропуска."""
    if not session_log["name"]:
        return
    lines, end, skipped = journal.since(session_log["written"])
    if not lines and not skipped:
        return
    if skipped:
        lines = [time.strftime("%Y-%m-%d %H:%M:%S ") + f"... пропущено строк журнала: {skipped} ...", *lines]

    def append(folder: Path) -> None:
        logs = folder / LOG_FOLDER
        logs.mkdir(exist_ok=True)
        with open(logs / session_log["name"], "a", encoding="utf-8") as handle:
            handle.write("".join(line + "\n" for line in lines))
            handle.flush()
            os.fsync(handle.fileno())
        for old in sorted(logs.glob("*.log"))[:-LOG_KEEP]:
            if old.name != session_log["name"]:
                old.unlink()

    try:
        esp_access(cfg, append)
        session_log["written"] = end
    except Exception as error:  # noqa: BLE001 - без журнала на ESP Recovery работает
        if not session_log.get("failed"):
            session_log["failed"] = True
            record(f"Журнал сеанса на разделе EFI не записан: {error}")


def read_logs(cfg: dict[str, Any], name: str = "") -> dict[str, Any]:
    """Журналы сеансов на ESP: список или один файл (конец до LOG_READ_MAX, как при чтении из системы)."""
    flush_session_log(cfg)

    def read(folder: Path) -> dict[str, Any]:
        logs = folder / LOG_FOLDER
        if name:
            path = logs / name
            if path.parent != logs or not path.is_file():
                raise ValueError("Журнал не найден")
            return {"name": name, "text": host.read_tail(str(path), LOG_READ_MAX)}
        items = [{"name": p.name, "size": p.stat().st_size, "mtime": int(p.stat().st_mtime)}
                 for p in sorted(logs.glob("*.log"), reverse=True)] if logs.is_dir() else []
        return {"items": items}

    return esp_access(cfg, read, write=False)
