"""Задание DNO Recovery: очередь редактора разделов с раздела EFI, выполняется без связи с сервером.

Задание «диск из образа» (kind image) - наоборот, со связью: проверив диск, Recovery просит сервер
восстановить его (запрос консоли job_restore: образ лежит на сервере), ждёт итога и так же возвращается в
систему или остаётся оператору. Так же идёт перенос разделов на цель клонирования (restore.transfer clone):
сервер переносит разделы с хоста-источника или образа, Recovery ждёт итога.

Порядок: блокировка дисков (lease), свежая разметка, сопоставление дисков по признакам (номера устройств
в Recovery могут отличаться), проверка отпечатка и очереди (model.simulate offline), пробный прогон,
выполнение с отметками шагов. Ход и журнал задания - EFI/DNO/job.log, итог - EFI/DNO/job.result.json
(пишутся после каждого шага коротким подключением ESP). Успех - возврат в систему (BootNext на запись,
с которой загружалась система), ошибка - Recovery остаётся и ждёт оператора.
"""

from __future__ import annotations

import json
import os
import secrets
import subprocess
import threading
import time
from pathlib import Path
from typing import Any

import remote_clone as host
from core.hosts.partitions import model

import journal
from journal import record, step_record
from profile_efi import esp_access, flush_session_log, write_file

# Состояние для консоли и ядра (agent-status): id, state (checking, running, done, failed), step, total,
# text, error, steps [[состояние, ошибка], ...].
state: dict[str, Any] = {}
# Журнал задания (то же, что в job.log): ядро дочитывает его по номеру строки (job-log).
lines: list[str] = []
LINES_LIMIT = 5000
_lock = threading.Lock()
_cfg: dict[str, Any] = {}
# Задание «диск из образа»: ожидание связи с сервером и итога переноса.
CONNECT_WAIT = 20 * 60
RESTORE_WAIT = 24 * 3600


class JobError(Exception):
    """Задание не может выполняться: причина уходит в итог."""


def public() -> dict[str, Any]:
    with _lock:
        if not state:
            return {}
        return dict(state, steps=[list(item) for item in state.get("steps", [])])


def log_since(since: int) -> dict[str, Any]:
    with _lock:
        start = max(0, int(since))
        return {"lines": lines[start:start + 500], "next": min(len(lines), start + 500)}


def _update(**fields: Any) -> None:
    with _lock:
        state.update(fields)


def _hook(line: str) -> None:
    with _lock:
        if state and len(lines) < LINES_LIMIT:
            lines.append(line)


def _flush(final: bool = False) -> None:
    """job.log и job.result.json на ESP; без ESP (USB) - только в памяти."""
    with _lock:
        text = "".join(line + "\n" for line in lines)
        snapshot = dict(state, steps=[list(item) for item in state.get("steps", [])])

    def write(folder: Path) -> None:
        write_file(folder, "job.log", text)
        if final:
            result = {"id": snapshot.get("id"), "state": snapshot.get("state"), "error": snapshot.get("error", ""),
                      "failed_step": snapshot.get("step", -1) if snapshot.get("state") == "failed" else -1,
                      "steps": snapshot.get("steps", []), "finished": int(time.time())}
            write_file(folder, "job.result.json", json.dumps(result, ensure_ascii=False))

    try:
        esp_access(_cfg, write)
    except Exception as error:  # noqa: BLE001 - задание идёт и без файлов на ESP
        record(f"Журнал задания на разделе EFI не записан: {error}")


def _mark(index: Any, mark: str, text: str = "") -> None:
    """Отметка шага скрипта хоста: журнал, состояние задания, после шага - файлы на ESP."""
    step_record(index, mark, text)
    try:
        number = int(index)
    except (TypeError, ValueError):
        return
    with _lock:
        steps = state.get("steps") or []
        if 0 <= number < len(steps):
            steps[number] = [mark, text if mark == "failed" else ""]
        if mark == "running":
            state.update(step=number, text=text)
    if mark in ("done", "failed"):
        _flush()


def run(cfg: dict[str, Any]) -> bool:
    """Выполнить задание профиля; True - все шаги выполнены."""
    global _cfg
    _cfg = cfg
    job = cfg["job"]
    texts = [str(text) for text in job.get("texts") or []]
    with _lock:
        state.clear()
        state.update(id=str(job.get("id") or ""), state="checking", step=-1, total=len(texts), text="", error="",
                     steps=[["pending", ""] for _ in texts])
        lines.clear()
    if _hook not in journal.hooks:
        journal.hooks.append(_hook)
    if job.get("kind") == "image":
        return _run_image(job, texts)
    record("Задание %s, хост %s, операций: %d" % (state["id"], job.get("host") or "?", len(texts)))
    for number, text in enumerate(texts):
        record(f"  {number + 1}. {text}")
    op = "job-" + secrets.token_hex(8)
    leased = False
    try:
        host.lease(op, int(job.get("lease_ttl") or 7200))
        leased = True
        record("Проверка разметки перед заданием")
        fresh = host.inspect()
        try:
            mapping = model.path_map(job.get("disks") or [], fresh)
            operations = model.translate(job.get("ops") or [], mapping)
        except model.ModelError as error:
            raise JobError(f"Диски хоста не совпадают с заданием: {error}") from None
        if model.offline_fingerprint(fresh, {mapping[d["path"]] for d in job.get("disks") or []}) != job.get("fingerprint"):
            raise JobError("Разметка изменилась после планирования задания: задание не выполнялось")
        locked = [value for value in (job.get("esp"), (cfg.get("esp") or {}).get("partuuid")) if value]
        try:
            checked = model.simulate(fresh, operations, offline=True, locked=locked)
        except model.ModelError as error:
            raise JobError(str(error)) from None
        if not checked["ok"]:
            bad = next(item for item in checked["operations"] if item["error"])
            raise JobError("Операция %d: %s" % (bad["index"] + 1, bad["error"]))
        if len(checked["steps"]) != len(texts):
            raise JobError("Шаги задания не совпадают с разметкой хоста: задание не выполнялось")
        host.step_mark = lambda *args, **kwargs: None
        host.part_apply({"op": op, "steps": checked["steps"], "dry_run": True})
        _update(state="running")
        record("Разметка совпадает с заданием, выполнение")
        host.step_mark = _mark
        reply = host.part_apply({"op": op, "steps": checked["steps"]})
        for note in reply.get("notes") or []:
            record(note)
        _update(state="done", step=len(texts) - 1, text="")
        record("Задание выполнено")
        return True
    except Exception as error:  # noqa: BLE001 - причина - в итог задания
        reason = str(error) if isinstance(error, (JobError, host.OpError, ValueError)) else \
            f"{type(error).__name__}: {error}"
        _update(state="failed", error=reason)
        record("Задание не выполнено: " + reason)
        return False
    finally:
        host.step_mark = step_record
        if leased:
            try:
                host.unlease(op)
            except Exception:  # noqa: BLE001
                pass
        _flush(final=True)


def _run_image(job: dict[str, Any], texts: list[str]) -> bool:
    """Диск из образа или цель клонирования: проверка дисков задания, запрос переноса серверу, ожидание итога."""
    import agent

    record("Задание %s, хост %s: %s" % (state["id"], job.get("host") or "?", texts[0] if texts else "образ"))
    try:
        record("Проверка разметки перед заданием")
        fresh = host.inspect()
        try:
            mapping = model.path_map(job.get("disks") or [], fresh)
        except model.ModelError as error:
            raise JobError(f"Диски хоста не совпадают с заданием: {error}") from None
        if model.offline_fingerprint(fresh, {mapping[d["path"]] for d in job.get("disks") or []}) != job.get("fingerprint"):
            raise JobError("Разметка изменилась после планирования задания: задание не выполнялось")
        target = mapping.get(str((job.get("restore") or {}).get("target") or ""))
        if not target:
            raise JobError("Диска задания нет на хосте: задание не выполнялось")
        _update(state="running")
        _mark(0, "running", texts[0] if texts else "")
        record("Ожидание связи с сервером")
        deadline = time.monotonic() + CONNECT_WAIT
        while not agent.connected.wait(2):
            if time.monotonic() > deadline:
                raise JobError("Нет связи с сервером: образ не получен")
        try:
            reply = agent.ask_core("job_restore", {"job": state["id"], "target": target}, timeout=600)
            clone = (job.get("restore") or {}).get("transfer") == "clone"
            record("Сервер начал перенос разделов" if clone else "Сервер начал восстановление диска %s" % target)
            done = agent.wait_reply(reply["id"] + ":done", time.monotonic() + RESTORE_WAIT)
        except ValueError as error:
            raise JobError(str(error)) from None
        for warning in done.get("warnings") or []:
            record(str(warning))
        if not done.get("ok"):
            raise JobError(str(done.get("error") or "Восстановление не выполнено"))
        _mark(0, "done")
        _update(state="done", step=0, text="")
        record("Задание выполнено")
        return True
    except Exception as error:  # noqa: BLE001 - причина - в итог задания
        reason = str(error) if isinstance(error, (JobError, host.OpError, ValueError)) else \
            f"{type(error).__name__}: {error}"
        if state.get("step", -1) == 0:
            _mark(0, "failed", reason)
        _update(state="failed", error=reason)
        record("Задание не выполнено: " + reason)
        return False
    finally:
        _flush(final=True)


def return_to_system(cfg: dict[str, Any]) -> None:
    """После выполненного задания: следующая загрузка - система (запись, с которой она загружалась), перезагрузка."""
    entry = str((cfg.get("job") or {}).get("system_boot") or "")
    if entry:
        try:
            host.efi_bootmgr(["-n", entry])
        except Exception as error:  # noqa: BLE001 - загрузка пойдёт по порядку UEFI
            record(f"Следующая загрузка не задана ({error}): загрузка по порядку UEFI")
    flush_session_log(cfg)
    os.sync()
    subprocess.run(["reboot", "-f"], check=True)
