"""Очистка: журналы прошлых сеансов, предыдущая версия Recovery и копии настроек GRUB установленных систем.

Один код для консоли и для сервера (команда recovery-storage). Вызывается под замком дисков (agent.lock)."""

from __future__ import annotations

from typing import Any, Callable

import remote_clone as host

from journal import record
from profile_efi import esp_access, flush_session_log, session_log


def grub_folder(root: dict[str, Any]) -> Callable[[Callable[[str], Any], bool], Any]:
    """Каталог GRUB установленной системы, подключённой на время работы."""
    def run(work: Callable[[str], Any], write: bool) -> Any:
        if write:
            host.no_hibernation()
        with host.GrubSystem(root, write=write) as top:
            return work(host.grub_paths(top)[0])

    return run


def storage(cfg: dict[str, Any], params: dict[str, Any]) -> dict[str, Any]:
    """params: action kept - список, clean - удалить logs (имена), previous (номер), grub ({system, id}). Ответ -
    host.storage_reply, у журналов ещё current - файл этого сеанса, его удалить нельзя."""
    if params.get("action") not in ("kept", "clean"):
        raise ValueError("Неизвестное действие очистки")
    if host.lease_holder():
        raise ValueError("Диск занят: дождитесь окончания операции")
    flush_session_log(cfg)
    found = host.grub_systems()
    systems = [{"system": root["uuid"] + ("/" + root["subvol"] if root["subvol"] else ""), "name": root["name"],
                "open": grub_folder(root)} for root in found["systems"] if not root["reason"]]
    current = session_log["name"]
    reply = host.storage_reply(params, lambda work, write: esp_access(cfg, lambda folder: work(str(folder)), write),
                               systems, current)
    twins = [root["reason"] for root in found["systems"] if root["reason"]]
    if twins and not reply["grub"]:
        reply["grub_reason"] = twins[0]
    for item in reply["logs"]:
        item["current"] = item["name"] == current
    if params["action"] == "clean":
        note(reply)
    return reply


def note(reply: dict[str, Any]) -> None:
    """Что удалено на самом деле - в журнал сеанса."""
    removed = reply["removed"]
    parts = [f"журналы сеансов ({len(removed['logs'])})"] if removed["logs"] else []
    parts += ["предыдущая версия Recovery"] if removed["previous"] else []
    parts += [f"копии настроек GRUB ({len(removed['grub'])})"] if removed["grub"] else []
    if parts:
        record("Очистка: удалены " + ", ".join(parts))
    for error in reply["errors"]:
        record("Очистка: " + error)
